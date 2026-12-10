#include "larp/loader/crash_report.h"

#include <windows.h>

#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <new>
#include <utility>

#include "larp/core/log.h"
#include "larp/core/log_ring.h"
#include "larp/loader/crash.h"

extern "C" NTSYSAPI NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW version);

namespace larp::crash {
namespace {

// ---- text made without the heap ----

// A piece of report text in a buffer on the stack; what does not fit is cut.
class Text {
 public:
  Text& s(std::string_view v) noexcept {
    const usize room = sizeof buf_ - n_;
    const usize n = v.size() < room ? v.size() : room;
    std::memcpy(buf_ + n_, v.data(), n);
    n_ += n;
    return *this;
  }
  Text& c(char v) noexcept { return s(std::string_view(&v, 1)); }
  // `0x1f`.
  Text& x(u64 v) noexcept { return s("0x").digits(v, 16, 1); }
  // `0x0000001f`: at least `width` hex digits.
  Text& x0(u64 v, unsigned width) noexcept { return s("0x").digits(v, 16, width); }
  // Two hex digits, no prefix.
  Text& byte(u8 v) noexcept { return digits(v, 16, 2); }
  Text& d(u64 v) noexcept { return digits(v, 10, 1); }
  // Decimal, zero-padded to `width`.
  Text& d0(u64 v, unsigned width) noexcept { return digits(v, 10, width); }
  // Wide text as UTF-8.
  Text& w(std::wstring_view v) noexcept {
    if (v.empty() || n_ == sizeof buf_) return *this;
    const int n = WideCharToMultiByte(CP_UTF8, 0, v.data(), static_cast<int>(v.size()), buf_ + n_,
                                      static_cast<int>(sizeof buf_ - n_), nullptr, nullptr);
    if (n > 0) n_ += static_cast<usize>(n);
    return *this;
  }
  [[nodiscard]] std::string_view view() const noexcept { return std::string_view(buf_, n_); }
  [[nodiscard]] bool empty() const noexcept { return n_ == 0; }
  void clear() noexcept { n_ = 0; }

 private:
  Text& digits(u64 v, unsigned base, unsigned width) noexcept {
    char rev[24];
    unsigned n = 0;
    do {
      rev[n++] = "0123456789abcdef"[v % base];
      v /= base;
    } while (v != 0);
    while (n < width && n < sizeof rev) rev[n++] = '0';
    while (n != 0) c(rev[--n]);
    return *this;
  }

  char buf_[1536];
  usize n_ = 0;
};

// ---- what the program told us ----

using Translate = std::optional<std::wstring> (*)(std::wstring_view);

// A path kept in fixed storage: set before the title runs, read by reports.
struct FixedPath {
  wchar_t text[520] = {};
  std::atomic<u32> len{0};

  void set(std::wstring_view v) noexcept {
    const usize n = v.size() < std::size(text) - 1 ? v.size() : std::size(text) - 1;
    len.store(0, std::memory_order_release);
    std::memcpy(text, v.data(), n * sizeof(wchar_t));
    text[n] = 0;
    len.store(static_cast<u32>(n), std::memory_order_release);
  }
  [[nodiscard]] std::wstring_view view() const noexcept {
    return std::wstring_view(text, len.load(std::memory_order_acquire));
  }
};

struct SummaryLine {
  char key[16] = {};
  char value[1000] = {};
  u32 key_len = 0;
  std::atomic<u32> value_len{0};
};

constexpr usize kSummaryLines = 16;
constexpr usize kCards = 4;

struct Machine {
  char windows[64] = {};
  usize windows_len = 0;
  char cards[kCards][256] = {};
  usize card_len[kCards] = {};
  usize card_count = 0;
};

constinit FixedPath g_dir;         // crash files go here
constinit FixedPath g_file;        // this run's crash file, once made
constinit FixedPath g_image_dir;   // the title's images are mapped from here
constinit FixedPath g_windows_dir;
constinit std::atomic<uptr> g_title_base{0};
constinit std::atomic<const std::vector<Site>*> g_sites{nullptr};
constinit SummaryLine g_summary[kSummaryLines];
constinit std::atomic<u32> g_summary_count{0};
constinit Machine g_machine;
constinit std::atomic<Translate> g_translate{nullptr};
constinit std::atomic<std::string*> g_capture{nullptr};
constinit std::atomic<bool> g_reporter_seen{false};
constinit std::atomic<u32> g_early_reports{0};

// The report thread.
constinit std::atomic<bool> g_started{false};
HANDLE g_wake = nullptr;
HANDLE g_done = nullptr;
HANDLE g_worker = nullptr;
DWORD g_worker_id = 0;
constinit std::atomic<bool> g_worker_lost{false};
constinit std::atomic<u32> g_busy{0};  // the thread whose report is being written
constinit std::atomic<detail::Job*> g_job{nullptr};
std::vector<u64> g_frames;  // kMaxFrames reserved, so a report's unwind does not allocate

// `LARP_MINIDUMP=1`: dbghelp's MiniDumpWriteDump, loaded at the start.
#pragma pack(push, 4)
struct DumpException {
  DWORD thread;
  const EXCEPTION_POINTERS* pointers;
  BOOL client_pointers;
};
#pragma pack(pop)
using WriteDump = BOOL(WINAPI*)(HANDLE process, DWORD pid, HANDLE file, u32 type, const DumpException* exception,
                                const void* user, const void* callback);
constexpr u32 kDumpIndirectMemory = 0x40;  // MiniDumpWithIndirectlyReferencedMemory
constexpr u32 kDumpThreadInfo = 0x1000;    // MiniDumpWithThreadInfo
WriteDump g_write_dump = nullptr;

// ---- names of codes ----

struct CodeName {
  u32 code;
  std::string_view name;
  std::string_view note;
};

constexpr CodeName kCodes[] = {
    {0xC0000005, "EXCEPTION_ACCESS_VIOLATION", ""},
    {0xC000001D, "EXCEPTION_ILLEGAL_INSTRUCTION", "an instruction this processor does not have"},
    {0xC0000096, "EXCEPTION_PRIV_INSTRUCTION", "an instruction only the system may run"},
    {0xC0000094, "EXCEPTION_INT_DIVIDE_BY_ZERO", ""},
    {0xC00000FD, "EXCEPTION_STACK_OVERFLOW", "the thread's stack is used up"},
    {0x80000003, "EXCEPTION_BREAKPOINT", "a breakpoint: a title asserts with one, fatal without a debugger"},
    {0x80000004, "EXCEPTION_SINGLE_STEP", ""},
    {0x80000001, "EXCEPTION_GUARD_PAGE", "a guard page was touched"},
    {0x80000002, "EXCEPTION_DATATYPE_MISALIGNMENT", ""},
    {0xC0000006, "EXCEPTION_IN_PAGE_ERROR", "a page of a mapped file could not be read"},
    {0xC0000008, "EXCEPTION_INVALID_HANDLE", ""},
    {0xC0000017, "STATUS_NO_MEMORY", ""},
    {0xC0000025, "EXCEPTION_NONCONTINUABLE_EXCEPTION", ""},
    {0xC0000026, "EXCEPTION_INVALID_DISPOSITION", ""},
    {0xC000008C, "EXCEPTION_ARRAY_BOUNDS_EXCEEDED", ""},
    {0xC000008D, "EXCEPTION_FLT_DENORMAL_OPERAND", ""},
    {0xC000008E, "EXCEPTION_FLT_DIVIDE_BY_ZERO", ""},
    {0xC000008F, "EXCEPTION_FLT_INEXACT_RESULT", ""},
    {0xC0000090, "EXCEPTION_FLT_INVALID_OPERATION", ""},
    {0xC0000091, "EXCEPTION_FLT_OVERFLOW", ""},
    {0xC0000092, "EXCEPTION_FLT_STACK_CHECK", ""},
    {0xC0000093, "EXCEPTION_FLT_UNDERFLOW", ""},
    {0xC0000095, "EXCEPTION_INT_OVERFLOW", ""},
    {0xC000012D, "STATUS_COMMITMENT_LIMIT", "the system has no memory left to commit"},
    {0xC0000135, "STATUS_DLL_NOT_FOUND", ""},
    {0xC0000139, "STATUS_ENTRYPOINT_NOT_FOUND", ""},
    {0xC000013A, "STATUS_CONTROL_C_EXIT", ""},
    {0xC0000142, "STATUS_DLL_INIT_FAILED", ""},
    {0xC0000374, "STATUS_HEAP_CORRUPTION", "the heap found its own data overwritten"},
    {0xC0000409, "STATUS_STACK_BUFFER_OVERRUN", "a fail-fast: the program ended itself at once on a failed check"},
    {0xC0000420, "STATUS_ASSERTION_FAILURE", ""},
    {0xC0000602, "STATUS_FAIL_FAST_EXCEPTION", "a fail-fast: the program ended itself at once on a failed check"},
    {0xE06D7363, "CPP_EXCEPTION", "a C++ exception"},
    {0x40010005, "DBG_CONTROL_C", ""},
    {0x40010006, "DBG_PRINTEXCEPTION_C", "debug output"},
    {0x4001000A, "DBG_PRINTEXCEPTION_WIDE_C", "debug output"},
    {0x406D1388, "MS_VC_EXCEPTION", "a thread's name being set"},
    {0x887A0005, "DXGI_ERROR_DEVICE_REMOVED", "the graphics card was lost"},
    {0x887A0006, "DXGI_ERROR_DEVICE_HUNG", "the graphics card stopped answering"},
    {0x887A0007, "DXGI_ERROR_DEVICE_RESET", "the graphics card was reset"},
    {0x887A0020, "DXGI_ERROR_DRIVER_INTERNAL_ERROR", "the graphics driver failed"},
};

const CodeName* code_entry(u32 code) noexcept {
  for (const CodeName& c : kCodes)
    if (c.code == code) return &c;
  return nullptr;
}

constexpr char lower(char ch) noexcept { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch; }

// `needle` (lower case) in `text`, whatever the text's case.
bool contains_lower(std::string_view text, std::string_view needle) noexcept {
  if (needle.size() > text.size()) return false;
  for (usize at = 0; at + needle.size() <= text.size(); ++at) {
    usize i = 0;
    while (i < needle.size() && lower(text[at + i]) == needle[i]) ++i;
    if (i == needle.size()) return true;
  }
  return false;
}

// ---- where an address is ----

enum class Owner : u8 { None, Title, TitleDll, Larp, System, Other };

struct Where {
  uptr base = 0;  // the module's; 0 for an address in none
  Owner owner = Owner::None;
  char name[160] = {};
  usize name_len = 0;

  [[nodiscard]] std::string_view module() const noexcept { return std::string_view(name, name_len); }
};

bool starts_with_path(std::wstring_view path, std::wstring_view dir) noexcept {
  if (dir.empty() || path.size() <= dir.size()) return false;
  return CompareStringOrdinal(path.data(), static_cast<int>(dir.size()), dir.data(), static_cast<int>(dir.size()),
                              TRUE) == CSTR_EQUAL;
}

// The Windows folder (start_reports reads it; read here where a report
// comes before that).
std::wstring_view windows_dir() noexcept {
  if (g_windows_dir.len.load(std::memory_order_acquire) == 0) {
    wchar_t windows[260];
    const UINT n = GetWindowsDirectoryW(windows, static_cast<UINT>(std::size(windows)));
    if (n != 0 && n < std::size(windows)) g_windows_dir.set(std::wstring_view(windows, n));
  }
  return g_windows_dir.view();
}

Where where(uptr address) noexcept {
  Where out;
  HMODULE mod = nullptr;
  // The module containing `address`; no reference taken.
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(address), &mod) == 0 ||
      mod == nullptr) {
    return out;
  }
  out.base = reinterpret_cast<uptr>(mod);
  wchar_t path[520];
  const DWORD len = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path)));
  const std::wstring_view full(path, len);
  const usize slash = full.rfind(L'\\');
  const std::wstring_view leaf = slash == std::wstring_view::npos ? full : full.substr(slash + 1);
  if (!leaf.empty()) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, leaf.data(), static_cast<int>(leaf.size()), out.name,
                                      static_cast<int>(sizeof out.name), nullptr, nullptr);
    out.name_len = n > 0 ? static_cast<usize>(n) : 0;
  }
  if (out.base == g_title_base.load(std::memory_order_acquire)) {
    out.owner = Owner::Title;
  } else if (mod == GetModuleHandleW(nullptr)) {
    out.owner = Owner::Larp;
  } else if (starts_with_path(full, g_image_dir.view())) {
    out.owner = Owner::TitleDll;
  } else if (starts_with_path(full, windows_dir())) {
    out.owner = Owner::System;
  } else {
    out.owner = Owner::Other;
  }
  return out;
}

std::string_view owner_tag(Owner owner) noexcept {
  switch (owner) {
    case Owner::Title: return "  [title]";
    case Owner::TitleDll: return "  [title dll]";
    case Owner::Larp: return "  [larp]";
    case Owner::System: return "  [system]";
    case Owner::Other: return "  [host dll]";
    case Owner::None: break;
  }
  return "";
}

// `module+0x12`, or the bare address.
void put_location(Text& t, const Where& w, uptr address) noexcept {
  if (w.base == 0) {
    t.x(address);
    return;
  }
  t.s(w.module()).s("+").x(address - w.base);
}

// The offset in its image of the function `address` is in, by the image's
// unwind data; nullopt for code without (a leaf function, a thunk of ours).
std::optional<u32> function_start(uptr address) noexcept {
  DWORD64 image = 0;
  const PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(address, &image, nullptr);
  if (entry == nullptr) return std::nullopt;
  return entry->BeginAddress;
}

// The name `base`'s export table gives the function starting at `start`.
std::string_view export_named(uptr base, u32 start) noexcept {
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return {};
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uptr>(dos->e_lfanew));
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return {};
  const u32 image_size = nt->OptionalHeader.SizeOfImage;
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (dir.VirtualAddress == 0 || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) || dir.VirtualAddress >= image_size) return {};
  const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
  const u32 names = exports->NumberOfNames < 100'000 ? exports->NumberOfNames : 100'000;
  const auto in_image = [image_size](u64 rva, u64 bytes) { return rva != 0 && rva + bytes <= image_size; };
  if (!in_image(exports->AddressOfFunctions, u64{exports->NumberOfFunctions} * 4) ||
      !in_image(exports->AddressOfNames, u64{names} * 4) || !in_image(exports->AddressOfNameOrdinals, u64{names} * 2)) {
    return {};
  }
  const auto* functions = reinterpret_cast<const u32*>(base + exports->AddressOfFunctions);
  const auto* name_rvas = reinterpret_cast<const u32*>(base + exports->AddressOfNames);
  const auto* ordinals = reinterpret_cast<const u16*>(base + exports->AddressOfNameOrdinals);
  for (u32 i = 0; i < names; ++i) {
    if (ordinals[i] >= exports->NumberOfFunctions || functions[ordinals[i]] != start) continue;
    if (!in_image(name_rvas[i], 1)) return {};
    const char* name = reinterpret_cast<const char*>(base + name_rvas[i]);
    const usize room = image_size - name_rvas[i];
    return std::string_view(name, strnlen(name, room < 96 ? room : 96));
  }
  return {};
}

// What the address is called, where something knows: for the title's
// executable the game tables' entry (the function it is in, else an
// instruction of that function the tables name, else the nearest entry
// below); for any other module the export its function starts at.
void put_name(Text& t, const Where& w, uptr address) noexcept {
  if (w.base == 0) return;
  const u32 rva = static_cast<u32>(address - w.base);
  const std::optional<u32> start = function_start(address);
  if (w.owner != Owner::Title) {
    if (!start) return;
    const std::string_view name = export_named(w.base, *start);
    if (!name.empty()) t.s("  ").s(name).s("+").x(rva - *start);
    return;
  }
  const std::vector<Site>* sites = g_sites.load(std::memory_order_acquire);
  if (sites == nullptr || sites->empty()) return;
  // The last entry at or below the address.
  auto after = std::upper_bound(sites->begin(), sites->end(), rva, [](u32 v, const Site& s) { return v < s.rva; });
  if (after == sites->begin()) return;
  // A trap names its own address and no other.
  if ((after - 1)->kind == SiteKind::Trap && (after - 1)->rva == rva) {
    t.s("  ").s((after - 1)->name);
    return;
  }
  while (after != sites->begin() && (after - 1)->kind == SiteKind::Trap) --after;
  if (after == sites->begin()) return;
  const Site& site = *(after - 1);
  const u32 off = rva - site.rva;
  if (start && site.rva == *start && site.kind != SiteKind::Site) {
    t.s("  ").s(site.name).s("+").x(off);
  } else if (start && site.rva >= *start) {
    t.s("  at ").s(site.name).s("+").x(off);
  } else if (off < 0x40000) {
    t.s("  (nearest known below: ").s(site.name).s("+").x(off).s(")");
  }
}

// What is at `address`, for an access violation there: nothing, memory
// reserved but never committed, a guard page, or the protection the access
// broke (with the module, for an image's pages). Each points at a different
// cause: a wild pointer, an allocation whose commit failed, a stack
// overrun, a write to code or constants.
void put_memory_at(Text& t, uptr address) noexcept {
  MEMORY_BASIC_INFORMATION info{};
  // Reads the address space's bookkeeping, not `address` itself.
  if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof info) == 0) {
    // Above the process's address space: Windows reports a non-canonical
    // address as all ones.
    t.s("outside the address space");
    return;
  }
  if (info.State == MEM_FREE) {
    t.s("nothing mapped there");
    return;
  }
  if (info.State == MEM_RESERVE) {
    t.s("reserved, never committed");
    return;
  }
  if ((info.Protect & PAGE_GUARD) != 0) {
    t.s("a guard page");
    return;
  }
  switch (info.Protect & 0xff) {
    case PAGE_NOACCESS: t.s("no access"); break;
    case PAGE_READONLY: t.s("read-only"); break;
    case PAGE_READWRITE: t.s("read-write"); break;
    case PAGE_WRITECOPY: t.s("copy-on-write"); break;
    case PAGE_EXECUTE: t.s("execute-only"); break;
    case PAGE_EXECUTE_READ: t.s("read-execute"); break;
    case PAGE_EXECUTE_READWRITE: t.s("read-write-execute"); break;
    case PAGE_EXECUTE_WRITECOPY: t.s("copy-on-write, executable"); break;
    default: t.s("protection ").x(info.Protect); break;
  }
  if (info.Type == MEM_IMAGE) {
    const Where w = where(address);
    if (w.base != 0) {
      t.s(", in ");
      put_location(t, w, address);
    }
  }
}

void put_access_violation(Text& t, const EXCEPTION_RECORD& record) noexcept {
  if (record.NumberParameters < 2) {
    t.s(" (access violation details unavailable: ").d(record.NumberParameters).s(" exception parameter(s))");
    return;
  }
  const ULONG_PTR* p = record.ExceptionInformation;
  t.s(" (").s(p[0] == 0 ? "read" : p[0] == 1 ? "write" : "execute").s(" ").x(p[1]).s(": ");
  put_memory_at(t, p[1]);
  t.s(")");
}

// The bytes at `at` as hex, as many as the longest x86 instruction (15),
// but none past the end of `at`'s page: the next page may not be mapped.
// For an instruction the CPU refused, they name it (0f 01 fd is rdpru),
// which the address alone does not. `at`'s page is readable.
void put_instruction_bytes(Text& t, uptr at) noexcept {
  const usize room = 0x1000 - (at & 0xfff);
  const usize n = room < 15 ? room : 15;
  const u8* bytes = reinterpret_cast<const u8*>(at);
  for (usize i = 0; i < n; ++i) {
    if (i != 0) t.c(' ');
    t.byte(bytes[i]);
  }
}

// `thread 4660 "title-main"`; a thread without a name gets where it started.
void put_thread(Text& t, u32 id) noexcept {
  t.s("thread ").d(id);
  const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, id);
  if (thread == nullptr) return;
  // ThreadNameInformation: a UNICODE_STRING, then its characters.
  alignas(8) u8 raw[sizeof(UNICODE_STRING) + 256 * sizeof(wchar_t)];
  ULONG got = 0;
  const NTSTATUS named = NtQueryInformationThread(thread, static_cast<THREADINFOCLASS>(38), raw, sizeof raw, &got);
  const auto* name = reinterpret_cast<const UNICODE_STRING*>(raw);
  if (named >= 0 && name->Length != 0 && name->Buffer != nullptr) {
    t.s(" \"").w(std::wstring_view(name->Buffer, name->Length / sizeof(wchar_t))).s("\"");
  } else {
    // ThreadQuerySetWin32StartAddress.
    uptr start = 0;
    if (NtQueryInformationThread(thread, static_cast<THREADINFOCLASS>(9), &start, sizeof start, nullptr) >= 0 &&
        start != 0) {
      t.s(" (unnamed, started at ");
      put_location(t, where(start), start);
      t.s(")");
    } else {
      t.s(" (unnamed)");
    }
  }
  CloseHandle(thread);
}

// ---- where a report goes ----

void write_all(HANDLE to, std::string_view text) noexcept {
  if (to == nullptr || to == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(to, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

// stderr is not buffered: the handle is written as the C runtime would.
void to_stderr(std::string_view text) noexcept {
  if (std::string* capture = g_capture.load(std::memory_order_acquire)) {
    capture->append(text);
    return;
  }
  write_all(GetStdHandle(STD_ERROR_HANDLE), text);
}

constexpr u32 kErr = 1;   // stderr (the play log)
constexpr u32 kFile = 2;  // the crash file
constexpr u32 kLog = 4;   // the crash log (crashes.log)
constexpr u32 kAll = kErr | kFile | kLog;

struct Sink {
  HANDLE file = INVALID_HANDLE_VALUE;
  HANDLE log = INVALID_HANDLE_VALUE;

  void put(u32 to, std::string_view text) const noexcept {
    if ((to & kErr) != 0) to_stderr(text);
    if ((to & kFile) != 0) write_all(file, text);
    if ((to & kLog) != 0) write_all(log, text);
  }
  // Writes the line `t` holds, and empties it.
  void line(u32 to, Text& t) const noexcept {
    t.c('\n');
    put(to, t.view());
    t.clear();
  }
};

HANDLE open_append(const wchar_t* path) noexcept {
  return CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

u64 unix_now() noexcept {
  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  const u64 ticks = (static_cast<u64>(ft.dwHighDateTime) << 32) | static_cast<u64>(ft.dwLowDateTime);
  constexpr u64 kUnixEpoch = 116444736000000000ULL;  // 1970 in 100 ns since 1601
  return ticks >= kUnixEpoch ? (ticks - kUnixEpoch) / 10'000'000ULL : 0;
}

void put_file_name(Text& t, const SYSTEMTIME& at) noexcept {
  t.s("crash-").d0(at.wYear, 4).d0(at.wMonth, 2).d0(at.wDay, 2).c('-').d0(at.wHour, 2).d0(at.wMinute, 2).d0(at.wSecond, 2);
}

// Makes this run's crash file (named for the local time) or, from the
// second report on, opens it to append. `first`: it was made now.
HANDLE open_crash_file(bool& first) noexcept {
  first = false;
  if (g_file.len.load(std::memory_order_acquire) != 0) return open_append(g_file.text);
  const std::wstring_view dir = g_dir.view();
  if (dir.empty()) return INVALID_HANDLE_VALUE;
  SYSTEMTIME now{};
  GetLocalTime(&now);
  Text name;
  put_file_name(name, now);
  wchar_t path[560];
  for (int attempt = 0; attempt < 2; ++attempt) {
    usize n = 0;
    const auto add = [&](std::wstring_view v) {
      for (const wchar_t ch : v)
        if (n + 1 < std::size(path)) path[n++] = ch;
    };
    const auto add_ascii = [&](std::string_view v) {
      for (const char ch : v)
        if (n + 1 < std::size(path)) path[n++] = static_cast<wchar_t>(ch);
    };
    add(dir);
    add(L"\\");
    add_ascii(name.view());
    if (attempt == 1) {
      // Another run made a file this second.
      Text pid;
      pid.c('-').d(GetCurrentProcessId());
      add_ascii(pid.view());
    }
    add(L".txt");
    path[n] = 0;
    const HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
      g_file.set(std::wstring_view(path, n));
      first = true;
      return file;
    }
    if (GetLastError() != ERROR_FILE_EXISTS) break;
  }
  return INVALID_HANDLE_VALUE;
}

// `logs\crash-20261208-225132.txt`: the file with the folder it is in.
void put_short_path(Text& t, std::wstring_view path) noexcept {
  const usize leaf = path.rfind(L'\\');
  if (leaf == std::wstring_view::npos || leaf == 0) {
    t.w(path);
    return;
  }
  const usize folder = path.rfind(L'\\', leaf - 1);
  t.w(folder == std::wstring_view::npos ? path : path.substr(folder + 1));
}

// ---- the parts of a report ----

void put_megabytes(Text& t, u64 bytes) noexcept { t.d(bytes >> 20).s(" MB"); }

// The crash file's part about the run.
void write_run(const Sink& sink) noexcept {
  Text t;
  sink.put(kFile, "---- this run ----\n");
  const auto key = [&t](std::string_view k) {
    t.s(k);
    for (usize i = k.size(); i < 12; ++i) t.c(' ');
  };
  const u32 lines = g_summary_count.load(std::memory_order_acquire);
  for (u32 i = 0; i < lines && i < kSummaryLines; ++i) {
    const SummaryLine& line = g_summary[i];
    key(std::string_view(line.key, line.key_len));
    t.s(std::string_view(line.value, line.value_len.load(std::memory_order_acquire)));
    sink.line(kFile, t);
  }
  if (g_machine.windows_len != 0) {
    key("windows");
    t.s(std::string_view(g_machine.windows, g_machine.windows_len));
    sink.line(kFile, t);
  }
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof memory;
  if (GlobalMemoryStatusEx(&memory) != 0) {
    key("memory");
    put_megabytes(t, memory.ullTotalPhys);
    t.s(", ");
    put_megabytes(t, memory.ullAvailPhys);
    t.s(" free now (").d(memory.dwMemoryLoad).s("% in use); commit ");
    put_megabytes(t, memory.ullTotalPageFile - memory.ullAvailPageFile);
    t.s(" of ");
    put_megabytes(t, memory.ullTotalPageFile);
    t.s("; this process's address space ");
    put_megabytes(t, memory.ullTotalVirtual - memory.ullAvailVirtual);
    t.s(" in use");
    sink.line(kFile, t);
  }
  for (usize i = 0; i < g_machine.card_count; ++i) {
    key("gpu");
    t.s(std::string_view(g_machine.cards[i], g_machine.card_len[i]));
    sink.line(kFile, t);
  }
}

// The crash file's copy of the log's last lines. What is still queued is
// written out first (for two seconds at most).
void write_log_lines(const Sink& sink) noexcept {
  log_flush();
  const LogRing& ring = log_ring();
  Text t;
  const u64 noted = ring.noted();
  t.s("---- the log's last lines (").d(noted < LogRing::kLines ? noted : LogRing::kLines).s(" of ").d(noted).s(") ----");
  sink.line(kFile, t);
  ring.read([&sink](u64, std::string_view line) {
    sink.put(kFile, line);
    sink.put(kFile, "\n");
  });
}

// Lines of the log's last ones that say the graphics card was lost: the
// cause of what failed after them, more often than not.
void write_gpu_lost(const Sink& sink, u32 to) noexcept {
  int shown = 0;
  log_ring().read([&](u64, std::string_view line) {
    if (shown >= 4 || !gpu_lost_line(line)) return;
    ++shown;
    sink.put(to, "  the graphics card was lost before this: ");
    sink.put(to, line);
    sink.put(to, "\n");
  });
}

void write_title_said(const Sink& sink, u32 to) noexcept {
  struct To {
    const Sink* sink;
    u32 to;
  } target{&sink, to};
  detail::title_said(
      [](void* raw, std::string_view line) {
        const To& out = *static_cast<const To*>(raw);
        out.sink->put(out.to, "  title said: ");
        out.sink->put(out.to, line);
        out.sink->put(out.to, "\n");
      },
      &target);
}

void write_frames(const Sink& sink, u32 to, const CONTEXT& context, uptr low, uptr high) noexcept {
  g_frames.clear();
  if (low < high) {
    unwind_into(context, low, high, g_frames);
  } else {
    g_frames.push_back(context.Rip);
  }
  Text t;
  for (usize i = 0; i < g_frames.size(); ++i) {
    const uptr address = static_cast<uptr>(g_frames[i]);
    const Where w = where(address);
    t.s("  #").d(i).s(i < 10 ? "  " : " ");
    put_location(t, w, address);
    t.s(owner_tag(w.owner));
    put_name(t, w, address);
    sink.line(to, t);
  }
}

void write_minidump(const Sink& sink, const detail::Job& job) noexcept {
  Text t;
  if (g_write_dump == nullptr) {
    sink.put(kFile, "minidump    none (LARP_MINIDUMP=1 writes one beside this file)\n");
    return;
  }
  wchar_t path[560];
  const std::wstring_view file = g_file.view();
  if (file.size() < 4 || file.size() + 1 > std::size(path)) return;
  std::memcpy(path, file.data(), file.size() * sizeof(wchar_t));
  std::memcpy(path + file.size() - 4, L".dmp", 5 * sizeof(wchar_t));
  t.s("minidump    ");
  put_short_path(t, std::wstring_view(path, file.size()));
  sink.put(kFile, t.view());
  t.clear();
  const HANDLE dump = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (dump == INVALID_HANDLE_VALUE) {
    sink.put(kFile, ": could not be made\n");
    return;
  }
  const DumpException exception{job.thread, job.info, FALSE};
  const BOOL ok = g_write_dump(GetCurrentProcess(), GetCurrentProcessId(), dump, kDumpThreadInfo | kDumpIndirectMemory,
                               job.info != nullptr ? &exception : nullptr, nullptr, nullptr);
  LARGE_INTEGER size{};
  GetFileSizeEx(dump, &size);
  CloseHandle(dump);
  if (ok != 0) {
    t.s(" (").d(static_cast<u64>(size.QuadPart) >> 10).s(" KB: threads, stacks and the memory they point at)");
  } else {
    t.s(": not written (error ").x(GetLastError()).s(")");
  }
  sink.line(kFile, t);
}

// MSVC's code for a C++ throw, and its magic first parameter.
constexpr DWORD kCppException = 0xE06D7363u;
constexpr uptr kCppMagic = 0x19930520;

// `larp crashed: EXCEPTION_BREAKPOINT in module+0x12`, without the file.
void put_crashed(Text& t, const detail::Job& job, const Where& w, uptr at) noexcept {
  t.s("larp crashed: ");
  if (job.what == nullptr) {
    // The failure's own first line, without our name in front.
    std::string_view text = job.text.substr(0, job.text.find('\n'));
    if (text.starts_with("larp: ")) text.remove_prefix(6);
    t.s(text.substr(0, 160));
    return;
  }
  const u32 code = job.info->ExceptionRecord->ExceptionCode;
  const std::string_view name = code_name(code);
  if (name.empty()) {
    t.s("exception ").x0(code, 8);
  } else {
    t.s(name);
  }
  t.s(" in ");
  put_location(t, w, at);
}

void run(const detail::Job& job) noexcept {
  Sink sink;
  Text t;
  const bool exception = job.what != nullptr;
  if (exception) {
    const char* missing = job.info == nullptr ? "null exception pointers"
                          : job.info->ExceptionRecord == nullptr || job.info->ContextRecord == nullptr
                              ? "exception record or context is null"
                              : nullptr;
    if (missing != nullptr) {
      t.s("larp: ").s(job.what).s(": ").s(missing);
      sink.line(kErr, t);
      return;
    }
  }
  const EXCEPTION_RECORD* record = exception ? job.info->ExceptionRecord : nullptr;
  const CONTEXT* context = exception ? job.info->ContextRecord : job.context;
  const uptr at =
      exception ? reinterpret_cast<uptr>(record->ExceptionAddress) : context != nullptr ? static_cast<uptr>(context->Rip) : 0;
  const Where w = where(at);

  // The files first: the crash file starts with the line a launcher shows.
  bool first = false;
  Text crashed;
  if (job.fatal) {
    sink.file = open_crash_file(first);
    if (const Path* log = detail::crash_log()) sink.log = open_append(log->c_str());
    put_crashed(crashed, job, w, at);
    if (sink.file != INVALID_HANDLE_VALUE) {
      crashed.s(" - see ");
      put_short_path(crashed, g_file.view());
    }
    crashed.c('\n');
    const u64 now = unix_now();
    if (first) {
      sink.put(kFile, crashed.view());
      SYSTEMTIME local{};
      GetLocalTime(&local);
      t.s("time        ").d0(local.wYear, 4).c('-').d0(local.wMonth, 2).c('-').d0(local.wDay, 2).c(' ');
      t.d0(local.wHour, 2).c(':').d0(local.wMinute, 2).c(':').d0(local.wSecond, 2);
      t.s(" local (unix ").d(now).s("), process ").d(GetCurrentProcessId());
      sink.line(kFile, t);
      sink.put(kFile, "\n");
    } else {
      sink.put(kFile, "\n---- later in the same run ----\n");
    }
    t.s("unix time ").d(now).s(", process ").d(GetCurrentProcessId());
    sink.line(kLog, t);
  }

  if (exception) {
    const DWORD code = record->ExceptionCode;
    const ULONG_PTR* p = record->ExceptionInformation;
    t.s("larp: ").s(job.what).c(' ').x0(code, 8).s(" at ");
    put_location(t, w, at);
    if (code == EXCEPTION_ACCESS_VIOLATION) {
      put_access_violation(t, *record);
    } else if (code == kCppException && record->NumberParameters >= 4 && p[0] == kCppMagic) {
      // The record has the four parameters of an MSVC throw. (The one part
      // of a report that uses the heap: a throw nobody caught is no fault
      // inside it.)
      const auto thrown = detail::thrown(std::span<const uptr>(p, EXCEPTION_MAXIMUM_PARAMETERS));
      if (thrown) {
        t.s(" (C++ ").s(*thrown).s(" thrown)");
      } else {
        t.s(" (C++ exception metadata unavailable)");
      }
    } else if ((code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION) &&
               detail::readable(at, 1)) {
      // The CPU refused the instruction at `at`; a raised code of that
      // value with no instruction there gives no bytes (upstream #5548).
      t.s(" (code ");
      put_instruction_bytes(t, at);
      t.s(")");
    }
    sink.line(kAll, t);
    t.s("  ");
    if (const CodeName* named = code_entry(code)) {
      t.s(named->name);
      if (!named->note.empty()) t.s(" (").s(named->note).s(")");
      t.s(", ");
    }
    put_thread(t, job.thread);
    sink.line(kAll, t);
    if (job.early != nullptr) {
      t.s("  written in full as it was raised: ").s(job.early);
      sink.line(kAll, t);
    }
    t.s("  rax ").x(context->Rax).s(" rbx ").x(context->Rbx).s(" rcx ").x(context->Rcx).s(" rdx ").x(context->Rdx);
    t.s(" rsi ").x(context->Rsi).s(" rdi ").x(context->Rdi).s(" rsp ").x(context->Rsp).s(" rbp ").x(context->Rbp);
    sink.line(kAll, t);
    t.s("  r8 ").x(context->R8).s(" r9 ").x(context->R9).s(" r10 ").x(context->R10).s(" r11 ").x(context->R11);
    t.s(" r12 ").x(context->R12).s(" r13 ").x(context->R13).s(" r14 ").x(context->R14).s(" r15 ").x(context->R15);
    sink.line(kAll, t);
    t.s("  rip ").x(context->Rip).s(" eflags ").x(context->EFlags);
    sink.line(kAll, t);
    write_frames(sink, kAll, *context, job.stack_low, job.stack_high);
    // A breakpoint is a title assertion. One of them fires on a pointer read
    // from the thread's static block (the texture-request job's lists at
    // +0x188 to +0x1C8): the words there say how wide the write that spoiled
    // it was.
    if (code == 0x80000003u && job.tls_block != 0) {
      t.s("  the title's thread-local block at ").x(job.tls_block).s(", +0x180 to +0x1c8:");
      for (uptr offset = 0x180; offset < 0x1D0; offset += 8) {
        t.c(' ').x(*reinterpret_cast<const u64*>(job.tls_block + offset));
      }
      sink.line(kAll, t);
    }
    if (job.fatal) {
      write_gpu_lost(sink, kErr | kFile);
      write_title_said(sink, kAll);
    }
  } else {
    // As before: the text and the title's last words, to stderr and the
    // crash log. The crash file also says who noticed, and from where.
    sink.put(kAll, job.text);
    sink.put(kAll, "\n");
    write_title_said(sink, kAll);
    if (job.fatal) {
      t.s("  ");
      put_thread(t, job.thread);
      sink.line(kFile, t);
      if (context != nullptr) write_frames(sink, kFile, *context, job.stack_low, job.stack_high);
      write_gpu_lost(sink, kFile);
    }
  }

  if (job.fatal) {
    sink.put(kLog, "\n");
    if (sink.log != INVALID_HANDLE_VALUE) CloseHandle(sink.log);
    sink.put(kErr, crashed.view());
    if (first) {
      sink.put(kFile, "\n");
      write_run(sink);
      write_minidump(sink, job);
      sink.put(kFile, "\n");
      write_log_lines(sink);
    }
    if (sink.file != INVALID_HANDLE_VALUE) {
      FlushFileBuffers(sink.file);
      CloseHandle(sink.file);
    }
  }
}

// run(), given up where it faults itself (memory a report reads may be gone):
// what was written until then stays, and a report that was not the end of
// the run does not become it.
void run_guarded(const detail::Job& job) noexcept {
  __try {
    run(job);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
}

DWORD WINAPI worker(void*) {
  SetThreadDescription(GetCurrentThread(), L"larp crash reports");
  for (;;) {
    WaitForSingleObject(g_wake, INFINITE);
    if (const detail::Job* job = g_job.load(std::memory_order_acquire)) run_guarded(*job);
    SetEvent(g_done);
  }
}

// The graphics cards Windows shows a desktop on, with their drivers'
// versions (the registry's, where the display's key names one).
void read_cards() noexcept {
  DISPLAY_DEVICEW device{};
  device.cb = sizeof device;
  wchar_t seen[kCards][128] = {};
  for (DWORD i = 0; i < 64 && g_machine.card_count < kCards && EnumDisplayDevicesW(nullptr, i, &device, 0) != 0; ++i) {
    if ((device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0 || device.DeviceString[0] == 0) continue;
    bool again = false;
    for (usize k = 0; k < g_machine.card_count; ++k) again = again || wcscmp(seen[k], device.DeviceString) == 0;
    if (again) continue;
    const usize slot = g_machine.card_count++;
    wcsncpy_s(seen[slot], device.DeviceString, _TRUNCATE);
    Text t;
    t.w(device.DeviceString);
    // `\Registry\Machine\System\CurrentControlSet\Control\Video\{..}\0000`.
    constexpr std::wstring_view kMachine = L"\\Registry\\Machine\\";
    const std::wstring_view key(device.DeviceKey);
    if (key.size() > kMachine.size() &&
        CompareStringOrdinal(key.data(), static_cast<int>(kMachine.size()), kMachine.data(),
                             static_cast<int>(kMachine.size()), TRUE) == CSTR_EQUAL) {
      const wchar_t* sub = device.DeviceKey + kMachine.size();
      wchar_t value[64] = {};
      DWORD bytes = static_cast<DWORD>(sizeof value - sizeof(wchar_t));
      if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"DriverVersion", RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS) {
        t.s(", driver ").w(value);
        bytes = static_cast<DWORD>(sizeof value - sizeof(wchar_t));
        std::memset(value, 0, sizeof value);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"DriverDate", RRF_RT_REG_SZ, nullptr, value, &bytes) == ERROR_SUCCESS)
          t.s(" of ").w(value);
      }
    }
    if ((device.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0) t.s(" (the main display's)");
    const std::string_view text = t.view();
    const usize n = text.size() < sizeof g_machine.cards[slot] ? text.size() : sizeof g_machine.cards[slot];
    std::memcpy(g_machine.cards[slot], text.data(), n);
    g_machine.card_len[slot] = n;
  }
}

void read_machine() noexcept {
  RTL_OSVERSIONINFOW version{};
  version.dwOSVersionInfoSize = sizeof version;
  if (RtlGetVersion(&version) >= 0) {
    Text t;
    t.d(version.dwMajorVersion).c('.').d(version.dwMinorVersion).c('.').d(version.dwBuildNumber);
    const std::string_view text = t.view();
    g_machine.windows_len = text.size() < sizeof g_machine.windows ? text.size() : sizeof g_machine.windows;
    std::memcpy(g_machine.windows, text.data(), g_machine.windows_len);
  }
  (void)windows_dir();
  read_cards();
}

std::wstring widen(std::string_view text) {
  if (text.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring out(n > 0 ? static_cast<usize>(n) : 0, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n);
  return out;
}

// A line added to the crash file after its report (the title's reporter
// runs after ours).
void append_to_crash_file(std::string_view line) noexcept {
  if (g_file.len.load(std::memory_order_acquire) == 0) return;
  const HANDLE file = open_append(g_file.text);
  if (file == INVALID_HANDLE_VALUE) return;
  write_all(file, line);
  write_all(file, "\n");
  CloseHandle(file);
}

}  // namespace

// ---- the pure parts ----

std::string_view code_name(u32 code) noexcept {
  const CodeName* entry = code_entry(code);
  return entry != nullptr ? entry->name : std::string_view{};
}

Severity classify(u32 code) noexcept {
  switch (code) {
    // crash.rs's FATAL list.
    case 0xC0000005:  // access violation
    case 0xC000001D:  // illegal instruction
    case 0xC0000096:  // privileged instruction
    case 0xC0000094:  // integer divide by zero
    case 0xC00000FD:  // stack overflow
    case 0x80000003:  // breakpoint
      return Severity::FirstChance;
    case 0xC0000374:  // heap corruption
    case 0xC0000409:  // fail-fast (a stack buffer overrun's code)
    case 0xC0000602:  // fail-fast exception
      return Severity::Fatal;
    default:
      return Severity::Quiet;
  }
}

usize format_module_rva(std::span<char> out, std::string_view module, u64 rva) noexcept {
  Text t;
  if (!module.empty()) t.s(module).s("+");
  t.x(rva);
  const std::string_view text = t.view();
  const usize n = text.size() < out.size() ? text.size() : out.size();
  std::memcpy(out.data(), text.data(), n);
  return n;
}

std::optional<ReporterFile> title_reporter_file(std::string_view line) noexcept {
  if (!is_title_reporter_line(line)) return std::nullopt;
  constexpr std::string_view kAdded = ":Added file '";
  const usize added = line.find(kAdded);
  if (added == std::string_view::npos) return std::nullopt;
  const usize label = added + kAdded.size();
  const usize label_end = line.find("' (", label);
  if (label_end == std::string_view::npos) return std::nullopt;
  const usize path = label_end + 3;
  const usize path_end = line.rfind(')');
  if (path_end == std::string_view::npos || path_end <= path) return std::nullopt;
  return ReporterFile{line.substr(label, label_end - label), line.substr(path, path_end - path)};
}

bool gpu_lost_line(std::string_view line) noexcept {
  constexpr std::string_view kNeedles[] = {
      "device removed", "device hung",  "device reset", "device_removed", "device_hung",
      "device_reset",   "0x887a0005",   "0x887a0006",   "0x887a0007",     "0x887a0020",
      "driver_internal_error",
  };
  for (const std::string_view needle : kNeedles)
    if (contains_lower(line, needle)) return true;
  return false;
}

std::string crash_file_name(u32 year, u32 month, u32 day, u32 hour, u32 minute, u32 second) {
  SYSTEMTIME at{};
  at.wYear = static_cast<WORD>(year);
  at.wMonth = static_cast<WORD>(month);
  at.wDay = static_cast<WORD>(day);
  at.wHour = static_cast<WORD>(hour);
  at.wMinute = static_cast<WORD>(minute);
  at.wSecond = static_cast<WORD>(second);
  Text t;
  put_file_name(t, at);
  t.s(".txt");
  return std::string(t.view());
}

std::string locate(uptr address) {
  Text t;
  put_location(t, where(address), address);
  return std::string(t.view());
}

namespace detail {

std::string access_violation_detail(const _EXCEPTION_RECORD& record) {
  Text t;
  put_access_violation(t, record);
  return std::string(t.view());
}

}  // namespace detail

// ---- what the program tells the reports ----

void set_crash_dir(const Path& dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  g_dir.set(dir.native());
}

void set_title_image(uptr base) { g_title_base.store(base, std::memory_order_release); }

void set_title_image_dir(const Path& dir) { g_image_dir.set(dir.native()); }

void set_known_sites(std::vector<Site> sites) {
  const uptr base = g_title_base.load(std::memory_order_acquire);
  // A number is kept only where the image has a function starting there.
  std::erase_if(sites, [base](const Site& s) {
    if (s.kind != SiteKind::Value) return false;
    if (base == 0) return true;
    const std::optional<u32> start = function_start(base + s.rva);
    return !start || *start != s.rva;
  });
  // By offset; of two entries for one offset the function's name stays.
  std::stable_sort(sites.begin(), sites.end(), [](const Site& a, const Site& b) {
    return a.rva != b.rva ? a.rva < b.rva : static_cast<u8>(a.kind) < static_cast<u8>(b.kind);
  });
  sites.erase(std::unique(sites.begin(), sites.end(), [](const Site& a, const Site& b) { return a.rva == b.rva; }),
              sites.end());
  const auto* fresh = new (std::nothrow) std::vector<Site>(std::move(sites));
  // The list before (none in a run) is leaked: a report may be reading it.
  g_sites.store(fresh, std::memory_order_release);
}

void set_summary(std::string_view key, std::string_view value) {
  key = key.substr(0, sizeof g_summary[0].key - 1);
  value = value.substr(0, sizeof g_summary[0].value);
  u32 count = g_summary_count.load(std::memory_order_acquire);
  u32 at = 0;
  while (at < count && std::string_view(g_summary[at].key, g_summary[at].key_len) != key) ++at;
  if (at == kSummaryLines) return;
  SummaryLine& line = g_summary[at];
  line.value_len.store(0, std::memory_order_release);
  std::memcpy(line.key, key.data(), key.size());
  line.key_len = static_cast<u32>(key.size());
  // One line: a line end in the value would break the file's form.
  for (usize i = 0; i < value.size(); ++i) line.value[i] = value[i] == '\n' || value[i] == '\r' ? ' ' : value[i];
  line.value_len.store(static_cast<u32>(value.size()), std::memory_order_release);
  if (at == count) g_summary_count.store(count + 1, std::memory_order_release);
}

void set_path_translator(std::optional<std::wstring> (*translate)(std::wstring_view)) {
  g_translate.store(translate, std::memory_order_release);
}

void start_reports() {
  if (g_started.exchange(true, std::memory_order_acq_rel)) return;
  read_machine();
  g_frames.reserve(kMaxFrames);
  char value[4] = {};
  if (GetEnvironmentVariableA("LARP_MINIDUMP", value, sizeof value) == 1 && value[0] == '1') {
    // Loaded now: a report must not wait for the loader.
    if (const HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
      g_write_dump = reinterpret_cast<WriteDump>(reinterpret_cast<void*>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
    }
  }
  g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (g_wake == nullptr || g_done == nullptr) return;
  // Its own small stack, committed as used.
  g_worker = CreateThread(nullptr, 256 * 1024, &worker, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_worker_id);
}

std::optional<Path> crash_file() {
  const std::wstring_view file = g_file.view();
  if (file.empty()) return std::nullopt;
  return Path(std::wstring(file));
}

namespace detail {

void report(Job& job) noexcept {
  const DWORD me = GetCurrentThreadId();
  // The report thread's own fault: nobody is left to write it.
  if (g_worker_id != 0 && me == g_worker_id) return;
  // One report at a time; a thread that fails while another's is written
  // waits for it. A fault inside our own writing (no report thread) is let go.
  u32 nobody = 0;
  for (int waited = 0; !g_busy.compare_exchange_strong(nobody, me, std::memory_order_acq_rel); nobody = 0) {
    if (nobody == me || ++waited > 20'000) return;
    Sleep(1);
  }
  bool written = false;
  if (g_worker != nullptr && !g_worker_lost.load(std::memory_order_acquire) &&
      WaitForSingleObject(g_worker, 0) == WAIT_TIMEOUT) {
    g_job.store(&job, std::memory_order_release);
    ResetEvent(g_done);
    SetEvent(g_wake);
    const HANDLE either[2] = {g_done, g_worker};
    const DWORD r = WaitForMultipleObjects(2, either, FALSE, 10'000);
    if (r == WAIT_OBJECT_0) {
      written = true;
    } else if (r == WAIT_TIMEOUT) {
      // It waits for something this thread holds (the loader's lock, most
      // likely). It is stopped where it is, for good, so `job` can go, and
      // this thread writes the report as it did before there was one.
      SuspendThread(g_worker);
      g_worker_lost.store(true, std::memory_order_release);
    }
    g_job.store(nullptr, std::memory_order_release);
  }
  if (!written) run_guarded(job);
  g_busy.store(0, std::memory_order_release);
}

void title_reporter_said(std::string_view line) {
  if (!g_reporter_seen.exchange(true, std::memory_order_acq_rel)) {
    log_text(Level::Error, "larp::crash",
             "the title reported a crash (its own crash reporter ran) - the cause is just before this in the log");
    if (g_file.len.load(std::memory_order_acquire) != 0) {
      append_to_crash_file("\nthe title's own crash reporter ran after this");
    } else {
      // No exception came by us: the reporter's own callers are the trace.
      CONTEXT context{};
      RtlCaptureContext(&context);
      ULONG_PTR low = 0, high = 0;
      GetCurrentThreadStackLimits(&low, &high);
      Job job;
      job.text = "larp: the title reported a crash (its own crash reporter ran); no exception reached larp before it";
      job.context = &context;
      job.thread = GetCurrentThreadId();
      job.stack_low = low;
      job.stack_high = high;
      job.fatal = true;
      report(job);
    }
  }
  const std::optional<ReporterFile> file = title_reporter_file(line);
  if (!file) return;
  // The title's path (`t:\..`) as a host path.
  const std::wstring title_path = widen(file->path);
  const Translate translate = g_translate.load(std::memory_order_acquire);
  const std::optional<std::wstring> host = translate != nullptr ? translate(title_path) : std::nullopt;
  Text t;
  t.s("the title's crash reporter attached '").s(file->label).s("': ").s(file->path);
  if (!host) {
    t.s(" (not on a drive of ours)");
  } else {
    t.s(" is ").w(*host);
    // Its text file is small and says what the title knew: copied beside
    // our crash file. Its minidump is left where it is.
    const std::wstring_view dir = g_dir.view();
    const usize slash = host->find_last_of(L"\\/");
    const std::wstring_view leaf =
        slash == std::wstring::npos ? std::wstring_view(*host) : std::wstring_view(*host).substr(slash + 1);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const bool text_file = leaf.ends_with(L".log") || leaf.ends_with(L".txt");
    if (text_file && !dir.empty() && GetFileAttributesExW(host->c_str(), GetFileExInfoStandard, &data) != 0 &&
        data.nFileSizeHigh == 0 && data.nFileSizeLow <= (16u << 20)) {
      std::wstring to(dir);
      to += L"\\title-";
      to += leaf;
      if (CopyFileW(host->c_str(), to.c_str(), FALSE) != 0) {
        t.s(", copied to ");
        put_short_path(t, to);
      } else {
        t.s(", not copied (error ").d(GetLastError()).s(")");
      }
    }
  }
  log_text(Level::Info, "larp::crash", t.view());
  append_to_crash_file(t.view());
}

bool take_early_report() noexcept {
  u32 made = g_early_reports.load(std::memory_order_relaxed);
  while (made < kEarlyReports) {
    if (g_early_reports.compare_exchange_weak(made, made + 1, std::memory_order_relaxed)) return true;
  }
  return false;
}

void capture_reports(std::string* to) noexcept { g_capture.store(to, std::memory_order_release); }

void reset_for_test() noexcept {
  g_dir.set({});
  g_file.set({});
  g_reporter_seen.store(false, std::memory_order_release);
  g_early_reports.store(0, std::memory_order_release);
  g_summary_count.store(0, std::memory_order_release);
}

}  // namespace detail

}  // namespace larp::crash

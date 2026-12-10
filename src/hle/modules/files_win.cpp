// Virtual drives over host folders (port of larp-hle modules/files.rs).
#include "larp/hle/modules/files.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <system_error>
#include <vector>

#include <windows.h>

#include "larp/core/log.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/host.h"
#include "larp/loader/crash.h"

// Host functions are always called as `::Name` or through LARP_HLE_HOST:
// inside this namespace the bare names are the title's overrides.
namespace larp::hle::files {

namespace {

constexpr std::wstring_view kVerbatim = L"\\\\?\\";

// Host paths from this length on take the `\\?\` form, which lifts the
// host's MAX_PATH limit (248 characters for a directory, 260 for a file).
constexpr usize kLong = 248;

bool is_separator(wchar_t c) noexcept { return c == L'\\' || c == L'/'; }

// Mounted drives by `letter - 'A'`: the host root (no trailing separator
// except for a bare drive root). Never destroyed.
struct Drives {
  std::shared_mutex lock;
  std::array<std::optional<std::wstring>, 26> roots;
};

Drives& drives() {
  static Drives* const all = new Drives;
  return *all;
}

// The mounted letters, bit `letter - 'A'`: read without a lock, so that a
// host path (`C:\...`) takes no lock and no decoding.
std::atomic<u32> g_mounted_mask{0};

std::optional<usize> drive_index(wchar_t letter) noexcept {
  if (letter >= L'a' && letter <= L'z') return static_cast<usize>(letter - L'a');
  if (letter >= L'A' && letter <= L'Z') return static_cast<usize>(letter - L'A');
  return std::nullopt;
}

bool is_mounted(usize index) noexcept {
  return (g_mounted_mask.load(std::memory_order_acquire) & (u32{1} << index)) != 0;
}

// `root` as UTF-16, absolute, without trailing separators (a drive root
// keeps its own).
std::wstring root_wide(const Path& root) {
  std::error_code ec;
  const Path absolute = std::filesystem::absolute(root, ec);
  std::wstring wide = ec ? root.native() : absolute.native();
  while (wide.size() > 3 && is_separator(wide.back())) wide.pop_back();
  return wide;
}

// `root` and the title's `tail` as a `\\?\` path. That form turns off the
// host's own clean-up, so `/` becomes `\` and `.` and `..` are resolved here
// (`..` stops at the root).
std::wstring verbatim(std::wstring_view root, std::wstring_view tail) {
  std::wstring out;
  if (root.starts_with(kVerbatim)) {
    out.assign(root);
  } else if (root.starts_with(L"\\\\")) {
    out.assign(kVerbatim);
    out += L"UNC\\";
    out += root.substr(2);
  } else {
    out.assign(kVerbatim);
    out += root;
  }
  while (!out.empty() && out.back() == L'\\') out.pop_back();

  std::vector<std::wstring_view> parts;
  usize at = 0;
  while (at <= tail.size()) {
    usize end = at;
    while (end < tail.size() && !is_separator(tail[end])) ++end;
    const std::wstring_view part = tail.substr(at, end - at);
    if (part.empty() || part == L".") {
      // nothing
    } else if (part == L"..") {
      if (!parts.empty()) parts.pop_back();
    } else {
      parts.push_back(part);
    }
    at = end + 1;
  }
  for (const std::wstring_view part : parts) {
    out.push_back(L'\\');
    out += part;
  }
  // A bare drive root (`\\?\C:`) names the volume's device; with the
  // separator it names the root directory (`\\?\C:\`).
  if (!out.empty() && out.back() == L':') out.push_back(L'\\');
  return out;
}

// Whether `tail` has a `.` or `..` component, the two the host resolves in a
// path that is not `\\?\`. (A name of dots and spaces, `.. ` or `...`, it
// only trims: that one cannot climb.) Asked for every path of a virtual
// drive, so it only looks: at each dot, which an ordinary path has one of.
bool has_dot_component(std::wstring_view tail) noexcept {
  for (usize at = tail.find(L'.'); at != std::wstring_view::npos; at = tail.find(L'.', at + 1)) {
    if (at != 0 && !is_separator(tail[at - 1])) continue;
    usize end = at + 1;
    if (end < tail.size() && tail[end] == L'.') ++end;
    if (end == tail.size() || is_separator(tail[end])) return true;
  }
  return false;
}

constexpr std::wstring_view kVerbatimUnc = L"\\\\?\\UNC\\";

// `root` and a `tail` with `.` or `..` in it (and no `\\?\` asked for):
// resolved as `verbatim` resolves them, `..` stopping at the root, and given
// back in the root's own form where the path is short, so the host reads it
// as it reads every other short path (a name's trailing dots and spaces are
// still the host's to take off, and a folder's last separator stays).
std::wstring resolved(std::wstring_view root, std::wstring_view tail) {
  std::wstring out = verbatim(root, tail);
  if (root.starts_with(kVerbatim)) return out;
  const bool unc = out.starts_with(kVerbatimUnc);
  const bool folder = is_separator(tail.back()) && out.back() != L'\\';
  // `\\?\UNC\server` is `\\server`; `\\?\C:\` is `C:\`.
  const usize prefix = unc ? kVerbatimUnc.size() - 2 : kVerbatim.size();
  if (out.size() - prefix + (folder ? 1 : 0) >= kLong) return out;
  if (unc) out.replace(0, kVerbatimUnc.size(), L"\\\\");
  else out.erase(0, kVerbatim.size());
  if (folder) out.push_back(L'\\');
  return out;
}

// Every title path at trace level, with the host path if rewritten.
LogSite& path_site() noexcept {
  static LogSite site{"hle.files", "title path: passed to the host", Level::Trace, 20, 0};
  return site;
}

void trace(std::wstring_view path, const std::optional<std::wstring>& host) {
  LogSite& site = path_site();
  if (!log_pass(site)) return;
  const std::string title = crash::detail::utf8(path);
  if (host) {
    const std::string rewritten = crash::detail::utf8(*host);
    const LogArg args[] = {log_arg("path", title), log_arg("host", rewritten)};
    log_emit(site, args);
  } else {
    const LogArg args[] = {log_arg("path", title)};
    log_emit(site, args);
  }
}

void trace_narrow(std::string_view path) {
  LogSite& site = path_site();
  if (!log_pass(site)) return;
  const LogArg args[] = {log_arg("path", path)};
  log_emit(site, args);
}

// A title's wide path: the host path when it is on a virtual drive, else the
// title's own pointer.
struct Wide {
  const wchar_t* title;
  std::optional<std::wstring> host;

  [[nodiscard]] const wchar_t* ptr() const noexcept { return host ? host->c_str() : title; }
};

Wide wide(const wchar_t* path) {
  if (path == nullptr) return Wide{path, std::nullopt};
  const std::wstring_view text(path);
  std::optional<std::wstring> host = translate(text);
  trace(text, host);
  return Wide{path, std::move(host)};
}

// An ASCII mode string (`"rb"`, `"w, ccs=UTF-8"`) for a wide CRT call.
std::wstring widen(const char* mode) {
  std::wstring out;
  if (mode == nullptr) return out;
  for (const char* c = mode; *c != '\0'; ++c) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*c)));
  return out;
}

// The C++ library: `std::basic_filebuf::open` goes through `_Fiopen`.
constexpr const char* kFiopen = "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z";
constexpr const char* kFiopenWide = "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z";

// `_Fiopen(const wchar_t* path, ios_base::openmode, int protection)`.
void* fiopen_wide(const wchar_t* path, i32 mode, i32 protection) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", void*(const wchar_t*, i32, i32))(
      p.ptr(), mode, protection);
}

// `_Fiopen(const char* path, ios_base::openmode, int protection)`.
void* fiopen(const char* path, i32 mode, i32 protection) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", void*(const wchar_t*, i32, i32))(
        p->c_str(), mode, protection);
  }
  return LARP_HLE_HOST("msvcp140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", void*(const char*, i32, i32))(
      path, mode, protection);
}

}  // namespace

namespace detail {

std::optional<usize> fread_total(usize size, usize count) noexcept {
  if (count != 0 && size > std::numeric_limits<usize>::max() / count) return std::nullopt;
  return size * count;
}

std::optional<char> pick_letter(u32 host_drives, std::wstring_view mounted) noexcept {
  for (char letter = 'Z'; letter >= 'D'; --letter) {
    const bool host_has = ((host_drives >> (letter - 'A')) & 1) != 0;
    if (!host_has && mounted.find(static_cast<wchar_t>(letter)) == std::wstring_view::npos) return letter;
  }
  return std::nullopt;
}

std::optional<std::wstring> narrow_host_path(const char* path) {
  if (path == nullptr) return std::nullopt;
  const std::string_view bytes(path);
  // The drive part is ASCII in every code page; nothing is decoded unless
  // the letter is mounted.
  std::string_view rest = bytes;
  if (rest.starts_with("\\\\?\\")) rest.remove_prefix(4);
  bool candidate = false;
  if (rest.size() >= 2 && rest[1] == ':') {
    const std::optional<usize> index = drive_index(static_cast<wchar_t>(static_cast<unsigned char>(rest[0])));
    candidate = index && is_mounted(*index);
  }
  if (!candidate) {
    trace_narrow(bytes);
    return std::nullopt;
  }
  if (bytes.size() > static_cast<usize>(std::numeric_limits<int>::max())) return std::nullopt;
  const int len = static_cast<int>(bytes.size());
  // Sizing call, then a call with room for `n` units.
  const int n = ::MultiByteToWideChar(CP_ACP, 0, bytes.data(), len, nullptr, 0);
  if (n < 0) return std::nullopt;
  std::wstring decoded(static_cast<usize>(n), L'\0');
  if (n > 0) ::MultiByteToWideChar(CP_ACP, 0, bytes.data(), len, decoded.data(), n);
  std::optional<std::wstring> host = translate(decoded);
  trace(decoded, host);
  return host;
}

std::wstring rewrite_with_root(std::wstring_view root, bool is_verbatim, std::wstring_view tail) {
  if (is_verbatim) return verbatim(root, tail);
  // Beyond the release, on purpose (design/HYBRID.md): the release resolves
  // `.` and `..` only where it writes the long form, and the host, cleaning a
  // short path up, takes `X:\..\name` above the drive's folder.
  if (has_dot_component(tail)) [[unlikely]] return resolved(root, tail);
  const bool needs_sep = tail.empty() || !is_separator(tail.front());
  if (root.size() + (needs_sep ? 1 : 0) + tail.size() >= kLong) return verbatim(root, tail);
  std::wstring out;
  out.reserve(root.size() + 1 + tail.size());
  out += root;
  // `X:` and `X:name` are relative to the root.
  if (needs_sep && (root.empty() || !is_separator(root.back()))) out.push_back(L'\\');
  out += tail;
  return out;
}

}  // namespace detail

std::optional<char> mount(const Path& root) {
  std::wstring wide_root = root_wide(root);
  Drives& all = drives();
  const std::unique_lock lock(all.lock);
  std::wstring mounted;
  for (usize i = 0; i < all.roots.size(); ++i) {
    if (!all.roots[i]) continue;
    if (*all.roots[i] == wide_root) return static_cast<char>('A' + i);
    mounted.push_back(static_cast<wchar_t>(L'A' + i));
  }
  const std::optional<char> letter = detail::pick_letter(::GetLogicalDrives(), mounted);
  if (!letter) return std::nullopt;
  {
    const std::string shown = crash::detail::utf8(root.native());
    const char drive[2] = {*letter, '\0'};
    LARP_LOG(Debug, "hle.files", "virtual drive: mounted", log_arg("drive", std::string_view(drive, 1)),
             log_arg("root", shown));
  }
  const usize index = static_cast<usize>(*letter - 'A');
  all.roots[index] = std::move(wide_root);
  g_mounted_mask.fetch_or(u32{1} << index, std::memory_order_release);
  return letter;
}

void mount_at(char letter, const Path& root) {
  unsigned char upper = static_cast<unsigned char>(letter);
  if (upper >= 'a' && upper <= 'z') upper = static_cast<unsigned char>(upper - 'a' + 'A');
  if (upper < 'A' || upper > 'Z') return;
  const u32 index = static_cast<u32>(upper - 'A');
  const bool hides_host_drive = ((::GetLogicalDrives() >> index) & 1) != 0;
  {
    const std::string shown = crash::detail::utf8(root.native());
    const char drive[2] = {static_cast<char>(upper), '\0'};
    LARP_LOG(Debug, "hle.files", "virtual drive: mounted", log_arg("drive", std::string_view(drive, 1)),
             log_arg("root", shown), log_arg("hides_host_drive", hides_host_drive));
  }
  std::wstring wide_root = root_wide(root);
  Drives& all = drives();
  const std::unique_lock lock(all.lock);
  all.roots[index] = std::move(wide_root);
  g_mounted_mask.fetch_or(u32{1} << index, std::memory_order_release);
}

std::optional<std::wstring> translate(std::wstring_view path) {
  const bool is_verbatim = path.starts_with(kVerbatim);
  const std::wstring_view rest = is_verbatim ? path.substr(kVerbatim.size()) : path;
  if (rest.size() < 2 || rest[1] != L':') return std::nullopt;
  const std::optional<usize> index = drive_index(rest[0]);
  if (!index || !is_mounted(*index)) return std::nullopt;
  Drives& all = drives();
  const std::shared_lock lock(all.lock);
  const std::optional<std::wstring>& root = all.roots[*index];
  if (!root) return std::nullopt;
  return detail::rewrite_with_root(*root, is_verbatim, rest.substr(2));
}

// kernel32 and its file API sets.

void* CreateFileW(const wchar_t* path, u32 access, u32 share, const void* security, u32 disposition, u32 flags,
                  void* templ) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "CreateFileW",
                       void*(const wchar_t*, u32, u32, const void*, u32, u32, void*))(
      p.ptr(), access, share, security, disposition, flags, templ);
}

void* CreateFileA(const char* path, u32 access, u32 share, const void* security, u32 disposition, u32 flags,
                  void* templ) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("kernel32.dll", "CreateFileW",
                         void*(const wchar_t*, u32, u32, const void*, u32, u32, void*))(
        p->c_str(), access, share, security, disposition, flags, templ);
  }
  return LARP_HLE_HOST("kernel32.dll", "CreateFileA", void*(const char*, u32, u32, const void*, u32, u32, void*))(
      path, access, share, security, disposition, flags, templ);
}

void* CreateFile2(const wchar_t* path, u32 access, u32 share, u32 disposition, const void* params) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "CreateFile2", void*(const wchar_t*, u32, u32, u32, const void*))(
      p.ptr(), access, share, disposition, params);
}

i32 DeleteFileA(const char* path) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("kernel32.dll", "DeleteFileW", i32(const wchar_t*))(p->c_str());
  }
  return LARP_HLE_HOST("kernel32.dll", "DeleteFileA", i32(const char*))(path);
}

i32 DeleteFileW(const wchar_t* path) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "DeleteFileW", i32(const wchar_t*))(p.ptr());
}

i32 RemoveDirectoryW(const wchar_t* path) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "RemoveDirectoryW", i32(const wchar_t*))(p.ptr());
}

i32 SetFileAttributesW(const wchar_t* path, u32 attributes) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "SetFileAttributesW", i32(const wchar_t*, u32))(p.ptr(), attributes);
}

u32 GetFileAttributesA(const char* path) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("kernel32.dll", "GetFileAttributesW", u32(const wchar_t*))(p->c_str());
  }
  return LARP_HLE_HOST("kernel32.dll", "GetFileAttributesA", u32(const char*))(path);
}

i32 CreateDirectoryW(const wchar_t* path, const void* security) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "CreateDirectoryW", i32(const wchar_t*, const void*))(p.ptr(), security);
}

i32 GetFileAttributesExW(const wchar_t* path, i32 level, void* info) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "GetFileAttributesExW", i32(const wchar_t*, i32, void*))(p.ptr(), level,
                                                                                               info);
}

u32 GetFileAttributesW(const wchar_t* path) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "GetFileAttributesW", u32(const wchar_t*))(p.ptr());
}

i32 GetDiskFreeSpaceExW(const wchar_t* path, u64* available, u64* total, u64* free_bytes) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "GetDiskFreeSpaceExW", i32(const wchar_t*, u64*, u64*, u64*))(
      p.ptr(), available, total, free_bytes);
}

i32 GetDiskFreeSpaceW(const wchar_t* root, u32* sectors_per_cluster, u32* bytes_per_sector, u32* free_clusters,
                      u32* clusters) {
  Wide p = wide(root);
  if (p.host) {
    std::wstring_view slice = *p.host;
    if (slice.starts_with(kVerbatim)) slice.remove_prefix(kVerbatim.size());
    if (slice.size() >= 3 && slice[1] == L':' && is_separator(slice[2])) *p.host = std::wstring(slice.substr(0, 3));
  }
  return LARP_HLE_HOST("kernel32.dll", "GetDiskFreeSpaceW", i32(const wchar_t*, u32*, u32*, u32*, u32*))(
      p.ptr(), sectors_per_cluster, bytes_per_sector, free_clusters, clusters);
}

void* FindFirstFileW(const wchar_t* path, void* data) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "FindFirstFileW", void*(const wchar_t*, void*))(p.ptr(), data);
}

void* FindFirstFileExW(const wchar_t* path, i32 level, void* data, i32 search, void* filter, u32 flags) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("kernel32.dll", "FindFirstFileExW", void*(const wchar_t*, i32, void*, i32, void*, u32))(
      p.ptr(), level, data, search, filter, flags);
}

i32 MoveFileExW(const wchar_t* from, const wchar_t* to, u32 flags) {
  const Wide source = wide(from);
  const Wide target = wide(to);
  return LARP_HLE_HOST("kernel32.dll", "MoveFileExW", i32(const wchar_t*, const wchar_t*, u32))(
      source.ptr(), target.ptr(), flags);
}

i32 SetCurrentDirectoryA(const char* path) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("kernel32.dll", "SetCurrentDirectoryW", i32(const wchar_t*))(p->c_str());
  }
  return LARP_HLE_HOST("kernel32.dll", "SetCurrentDirectoryA", i32(const char*))(path);
}

// The C runtime (ucrtbase, which the title's CRT imports bind to).

void* _wfopen(const wchar_t* path, const wchar_t* mode) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wfopen", void*(const wchar_t*, const wchar_t*))(p.ptr(), mode);
}

i32 _wfopen_s(void** out, const wchar_t* path, const wchar_t* mode) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wfopen_s", i32(void**, const wchar_t*, const wchar_t*))(out, p.ptr(),
                                                                                                mode);
}

void* _wfsopen(const wchar_t* path, const wchar_t* mode, i32 share) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wfsopen", void*(const wchar_t*, const wchar_t*, i32))(p.ptr(), mode,
                                                                                              share);
}

// Kernel reads into title memory. The GPU side leaves blocks of title GPU
// buffers read-only to see the title's next write, and the kernel's writes
// fail there instead of faulting into its handler; the title's synchronous
// reads (title+0x313fc0) read straight into 4 KiB-aligned destinations and
// retry a failed `ReadFile` forever. So the destination is opened first. A
// block guarded again before the kernel writes it (the guard over all the
// views of a page protects other views from other threads) fails that
// `ReadFile`, and the title's retry opens it again; `fread` has no such
// retry and reads beside instead (see there).
i32 ReadFile(void* file, u8* buffer, u32 len, u32* read, void* overlapped) {
  const uptr at = reinterpret_cast<uptr>(buffer);
  // Opened before the read; the consumers of the bytes are told once they
  // are in, whether the read succeeded or failed (part may be written).
  kernel_write_begins(at, len);
  i32 done = 0;
  DWORD error = 0;
  {
    // The kernel's write into a page that is not mapped fails the read with
    // no fault a handler could wait out: no change of the runtime's takes a
    // view under these bytes away meanwhile (a view is taken away whole and
    // mapped again to change one page of it, xmem). A read that completes
    // later (overlapped) is not held.
    const TitleMemoryReading held(at, len);
    done = LARP_HLE_HOST("kernel32.dll", "ReadFile", i32(void*, u8*, u32, u32*, void*))(file, buffer, len, read,
                                                                                       overlapped);
    error = ::GetLastError();
  }
  // An overlapped read still under way gets its bytes later, and nothing
  // here sees it end: its consumers are told now, before the bytes are in.
  // The title's callers read synchronously, so any such read says that
  // premise is wrong (said with their count, at each power of two).
  if (done == 0 && error == ERROR_IO_PENDING) {
    static std::atomic<u64> pending{0};
    const u64 n = pending.fetch_add(1, std::memory_order_relaxed) + 1;
    if (std::has_single_bit(n)) {
      LARP_LOG(Warn, "hle.files",
               "ReadFile: an overlapped read into title memory completes later; its consumers are told before "
               "its bytes are in",
               log_arg("n", n), log_arg("len", len), log_arg("buffer", static_cast<const void*>(buffer)));
    }
  }
  kernel_wrote(at, len);
  // The title reads the read's own error, not one of the telling's.
  ::SetLastError(error);
  return done;
}

// The host CRT reads large requests straight into the caller's buffer
// through the kernel, whose write fails on a guarded block instead of
// faulting into the guard. So the bytes are read beside, a chunk at a time
// (a caller may ask for far more than the file holds), and copied in from
// user mode, where a guarded block faults into the guard like the title's
// own writes. Returns the items read, as the CRT does; the bytes of a
// partial last item are copied too, as the CRT leaves them.
usize fread(u8* buffer, usize size, usize count, void* stream) {
  const auto read = LARP_HLE_HOST("ucrtbase.dll", "fread", usize(u8*, usize, usize, void*));
  // An overflowing request goes to the CRT as it is, never through the
  // chunked copy: a total saturated to the maximum would stream the whole
  // file past the caller's buffer, where the CRT's own arithmetic wraps
  // (upstream #4945).
  const std::optional<usize> asked = detail::fread_total(size, count);
  if (!asked) return read(buffer, size, count, stream);
  const usize total = *asked;
  if (buffer == nullptr || total == 0) {
    // The CRT's own checks and answer (EINVAL, or nothing to read).
    return read(buffer, size, count, stream);
  }
  constexpr usize kChunk = usize{1} << 20;
  // One buffer for each thread, kept between calls (never above a chunk).
  thread_local std::vector<u8> t_beside;
  thread_local bool t_beside_taken = false;
  const usize cap = std::min(total, kChunk);
  const auto read_into = [&](std::vector<u8>& beside) {
    if (beside.size() < cap) beside.resize(cap);
    usize done = 0;
    while (done < total) {
      const usize want = std::min(total - done, kChunk);
      const usize n = read(beside.data(), 1, want, stream);
      if (n > 0) {
        // Opened before the copy; the consumers are told once the bytes are in.
        const uptr at = reinterpret_cast<uptr>(buffer) + done;
        kernel_write_begins(at, n);
        // The caller's buffer holds `size * count` bytes, and `done + n` is
        // at most that.
        std::copy_n(beside.data(), n, buffer + done);
        kernel_wrote(at, n);
        done += n;
      }
      if (n < want) break;
    }
    return done / size;
  };
  if (t_beside_taken) {
    // (A read inside a read on this thread: its own buffer.)
    std::vector<u8> own(cap);
    return read_into(own);
  }
  t_beside_taken = true;
  const usize items = read_into(t_beside);
  t_beside_taken = false;
  return items;
}

void* fopen(const char* path, const char* mode) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    const std::wstring wide_mode = widen(mode);
    return LARP_HLE_HOST("ucrtbase.dll", "_wfopen", void*(const wchar_t*, const wchar_t*))(p->c_str(),
                                                                                         wide_mode.c_str());
  }
  return LARP_HLE_HOST("ucrtbase.dll", "fopen", void*(const char*, const char*))(path, mode);
}

i32 fopen_s(void** out, const char* path, const char* mode) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    const std::wstring wide_mode = widen(mode);
    return LARP_HLE_HOST("ucrtbase.dll", "_wfopen_s", i32(void**, const wchar_t*, const wchar_t*))(
        out, p->c_str(), wide_mode.c_str());
  }
  return LARP_HLE_HOST("ucrtbase.dll", "fopen_s", i32(void**, const char*, const char*))(out, path, mode);
}

i32 _open(const char* path, i32 flags, i32 mode) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("ucrtbase.dll", "_wopen", i32(const wchar_t*, i32, i32))(p->c_str(), flags, mode);
  }
  return LARP_HLE_HOST("ucrtbase.dll", "_open", i32(const char*, i32, i32))(path, flags, mode);
}

i32 _wopen(const wchar_t* path, i32 flags, i32 mode) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wopen", i32(const wchar_t*, i32, i32))(p.ptr(), flags, mode);
}

i32 _wstat64(const wchar_t* path, void* stat) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wstat64", i32(const wchar_t*, void*))(p.ptr(), stat);
}

i32 _stat64i32(const char* path, void* stat) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("ucrtbase.dll", "_wstat64i32", i32(const wchar_t*, void*))(p->c_str(), stat);
  }
  return LARP_HLE_HOST("ucrtbase.dll", "_stat64i32", i32(const char*, void*))(path, stat);
}

i32 remove(const char* path) {
  if (const std::optional<std::wstring> p = detail::narrow_host_path(path)) {
    return LARP_HLE_HOST("ucrtbase.dll", "_wremove", i32(const wchar_t*))(p->c_str());
  }
  return LARP_HLE_HOST("ucrtbase.dll", "remove", i32(const char*))(path);
}

i32 _wchmod(const wchar_t* path, i32 mode) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wchmod", i32(const wchar_t*, i32))(p.ptr(), mode);
}

i32 _wutime64(const wchar_t* path, void* times) {
  const Wide p = wide(path);
  return LARP_HLE_HOST("ucrtbase.dll", "_wutime64", i32(const wchar_t*, void*))(p.ptr(), times);
}

HleModule module() {
  static constexpr std::string_view kDlls[] = {
      "kernel32.dll",
      "kernelbase.dll",
      "api-ms-win-core-file-*",
      "api-ms-win-core-processenvironment-*",
      "ucrtbase.dll",
      "api-ms-win-crt-stdio-*",
      "api-ms-win-crt-filesystem-*",
      "api-ms-win-crt-time-*",
      "msvcp140.dll",
  };
  return HleModule{
      "files",
      kDlls,
      {
          LARP_HLE_EXPORT(ReadFile),
          LARP_HLE_EXPORT(fread),
          LARP_HLE_EXPORT(CreateFileW),
          LARP_HLE_EXPORT(CreateFileA),
          LARP_HLE_EXPORT(CreateFile2),
          LARP_HLE_EXPORT(DeleteFileA),
          LARP_HLE_EXPORT(DeleteFileW),
          LARP_HLE_EXPORT(RemoveDirectoryW),
          LARP_HLE_EXPORT(SetFileAttributesW),
          LARP_HLE_EXPORT(GetFileAttributesA),
          LARP_HLE_EXPORT(CreateDirectoryW),
          LARP_HLE_EXPORT(GetFileAttributesW),
          LARP_HLE_EXPORT(GetFileAttributesExW),
          LARP_HLE_EXPORT(GetDiskFreeSpaceExW),
          LARP_HLE_EXPORT(GetDiskFreeSpaceW),
          LARP_HLE_EXPORT(FindFirstFileW),
          LARP_HLE_EXPORT(FindFirstFileExW),
          LARP_HLE_EXPORT(MoveFileExW),
          LARP_HLE_EXPORT(SetCurrentDirectoryA),
          LARP_HLE_EXPORT(_wfopen),
          LARP_HLE_EXPORT(_wfopen_s),
          LARP_HLE_EXPORT(_wfsopen),
          LARP_HLE_EXPORT(fopen),
          LARP_HLE_EXPORT(fopen_s),
          LARP_HLE_EXPORT(_open),
          LARP_HLE_EXPORT(_wopen),
          LARP_HLE_EXPORT(_wstat64),
          LARP_HLE_EXPORT(_stat64i32),
          LARP_HLE_EXPORT(remove),
          LARP_HLE_EXPORT(_wchmod),
          LARP_HLE_EXPORT(_wutime64),
          HleExport{kFiopen, reinterpret_cast<uptr>(&fiopen)},
          HleExport{kFiopenWide, reinterpret_cast<uptr>(&fiopen_wide)},
      },
  };
}

}  // namespace larp::hle::files

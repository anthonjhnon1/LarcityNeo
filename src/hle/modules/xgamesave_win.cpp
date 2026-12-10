// XGameSave (port of larp-hle modules/xgamesave.rs); see the header for the
// on-disk layout.
#include "larp/hle/modules/xgamesave.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <system_error>

#include "larp/core/log.h"
#include "larp/hle/modules/storage.h"
#include "larp/hle/modules/xasync.h"
// The only user's id, Rust `xuser::XUID`. That header was not among the
// attached ones: the constant is assumed to be spelled `kXuid`, by the
// naming of the other ported constants.
#include "larp/hle/modules/xuser.h"
#include "larp/hle/runtime.h"

#include <windows.h>

namespace larp::hle::xgamesave {

namespace {

using detail::Blob;
using detail::Container;
using detail::Provider;
using detail::Update;
using xasync::AsyncBlock;
using xgameruntime::Object;
namespace fs = std::filesystem;

// Per user and title, as documented.
constexpr u64 kQuota = u64{256} << 20;
// What one update may write in all, as documented.
constexpr usize kMaxUpdate = usize{16} << 20;
const wchar_t kManifest[] = L"manifest";
// Beside the manifest: the number of blob names it holds (u32 LE). Not a
// number, so no blob file has this name (upstream #5210).
const wchar_t kBlobCount[] = L"blobs";
// Readable part of a container's folder name, at most.
constexpr usize kReadable = 100;
// One blob as the public API lays it out: name, size, data.
constexpr usize kBlob = 24;

// Every save operation, so none sees another's half-made version.
std::mutex g_saves;

// ---- host files ----

std::error_code last_error() { return {static_cast<int>(::GetLastError()), std::system_category()}; }
std::error_code not_found() { return std::make_error_code(std::errc::no_such_file_or_directory); }
bool is_not_found(const std::error_code& ec) { return ec == std::errc::no_such_file_or_directory; }

// UTF-8 of a host name; `strict` fails on unpaired surrogates, else they
// become U+FFFD.
std::optional<std::string> utf8(std::wstring_view wide, bool strict) {
  if (wide.empty()) return std::string();
  const DWORD flags = strict ? WC_ERR_INVALID_CHARS : 0;
  const int size = static_cast<int>(wide.size());
  const int n = ::WideCharToMultiByte(CP_UTF8, flags, wide.data(), size, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return std::nullopt;
  std::string out(static_cast<usize>(n), '\0');
  if (::WideCharToMultiByte(CP_UTF8, flags, wide.data(), size, out.data(), n, nullptr, nullptr) != n) {
    return std::nullopt;
  }
  return out;
}

std::string lossy(std::wstring_view wide) { return utf8(wide, false).value_or(std::string()); }

bool valid_utf8(std::string_view s) noexcept {
  usize i = 0;
  while (i < s.size()) {
    const u8 b = static_cast<u8>(s[i]);
    if (b < 0x80) {
      ++i;
      continue;
    }
    usize more = 0;
    u32 cp = 0;
    u32 least = 0;
    if ((b & 0xE0) == 0xC0) {
      more = 1, cp = b & 0x1Fu, least = 0x80;
    } else if ((b & 0xF0) == 0xE0) {
      more = 2, cp = b & 0x0Fu, least = 0x800;
    } else if ((b & 0xF8) == 0xF0) {
      more = 3, cp = b & 0x07u, least = 0x10000;
    } else {
      return false;
    }
    if (s.size() - i <= more) return false;
    for (usize k = 1; k <= more; ++k) {
      const u8 c = static_cast<u8>(s[i + k]);
      if ((c & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (c & 0x3Fu);
    }
    if (cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += more + 1;
  }
  return true;
}

// Creates (or replaces) the file, writes it and flushes it to disk.
std::error_code write_file(const Path& path, std::span<const u8> data) {
  const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return last_error();
  std::error_code ec;
  while (!data.empty()) {
    const DWORD chunk = static_cast<DWORD>(std::min<usize>(data.size(), usize{1} << 30));
    DWORD written = 0;
    if (::WriteFile(file, data.data(), chunk, &written, nullptr) == 0) {
      ec = last_error();
      break;
    }
    if (written == 0) {
      ec = std::make_error_code(std::errc::io_error);
      break;
    }
    data = data.subspan(written);
  }
  if (!ec && ::FlushFileBuffers(file) == 0) ec = last_error();
  ::CloseHandle(file);
  return ec;
}

std::expected<std::vector<u8>, std::error_code> read_file(const Path& path) {
  const HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return std::unexpected(last_error());
  LARGE_INTEGER size{};
  if (::GetFileSizeEx(file, &size) == 0) {
    const std::error_code ec = last_error();
    ::CloseHandle(file);
    return std::unexpected(ec);
  }
  std::vector<u8> out(static_cast<usize>(size.QuadPart));
  usize done = 0;
  while (done < out.size()) {
    const DWORD chunk = static_cast<DWORD>(std::min<usize>(out.size() - done, usize{1} << 30));
    DWORD got = 0;
    if (::ReadFile(file, out.data() + done, chunk, &got, nullptr) == 0) {
      const std::error_code ec = last_error();
      ::CloseHandle(file);
      return std::unexpected(ec);
    }
    if (got == 0) break;
    done += got;
  }
  out.resize(done);
  ::CloseHandle(file);
  return out;
}

// Removes a folder and all in it; a missing one is an error, as in the Rust.
std::error_code remove_dir_all(const Path& path) {
  std::error_code ec;
  const fs::file_status status = fs::symlink_status(path, ec);
  if (status.type() == fs::file_type::not_found) return not_found();
  if (ec) return ec;
  fs::remove_all(path, ec);
  return ec;
}

// The entries of a folder; an entry that cannot be read ends the listing.
std::error_code list(const Path& dir, std::vector<Path>& out) {
  std::error_code ec;
  fs::directory_iterator it(dir, ec);
  if (ec) return ec;
  for (const fs::directory_iterator end; it != end;) {
    out.push_back(it->path());
    std::error_code step;
    it.increment(step);
    if (step) break;
  }
  return {};
}

std::error_code rename_over(const Path& from, const Path& to) {
  if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) == 0) return last_error();
  return {};
}

// Seconds since the Unix epoch of the file's last write; 0 if unknown.
i64 modified_seconds(const Path& path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) == 0) return 0;
  const u64 ticks = (u64{data.ftLastWriteTime.dwHighDateTime} << 32) | data.ftLastWriteTime.dwLowDateTime;
  constexpr u64 kEpoch = 116'444'736'000'000'000ull;
  if (ticks < kEpoch) return 0;
  return static_cast<i64>((ticks - kEpoch) / 10'000'000ull);
}

// A decimal `u64` as the Rust parses one: an optional `+`, digits, no
// overflow.
std::optional<u64> parse_u64(std::string_view text) noexcept {
  if (!text.empty() && text.front() == '+') text.remove_prefix(1);
  if (text.empty()) return std::nullopt;
  u64 value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return std::nullopt;
    const u64 digit = static_cast<u64>(c - '0');
    if (value > (~u64{0} - digit) / 10) return std::nullopt;
    value = value * 10 + digit;
  }
  return value;
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// ---- versions ----

// A committed version of a container.
struct Version {
  Path dir;
  // Includes occupied newer numbers whose version could not be read.
  u64 highest = 0;
  std::string name;
  std::string display;
  // Blob names; blob `i` is the file `i`.
  std::vector<std::string> blobs;

  [[nodiscard]] Path blob(usize i) const { return dir / std::to_string(i); }

  [[nodiscard]] std::vector<std::pair<std::string, u64>> sizes() const {
    std::vector<std::pair<std::string, u64>> out;
    out.reserve(blobs.size());
    for (usize i = 0; i < blobs.size(); ++i) {
      std::error_code ec;
      const std::uintmax_t size = fs::file_size(blob(i), ec);
      out.emplace_back(blobs[i], ec ? u64{0} : static_cast<u64>(size));
    }
    return out;
  }

  [[nodiscard]] u64 total() const {
    u64 sum = 0;
    for (const auto& entry : sizes()) sum += entry.second;
    return sum;
  }
};

using Current = std::expected<std::optional<Version>, std::error_code>;

// `v<number>` as a version's number: decimal, no leading zero.
std::optional<u64> version_number(std::string_view name) {
  if (!name.starts_with('v')) return std::nullopt;
  const std::string_view digits = name.substr(1);
  if (digits.empty() || digits.front() == '0') return std::nullopt;
  u64 value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') return std::nullopt;
    const u64 digit = static_cast<u64>(c - '0');
    if (value > (~u64{0} - digit) / 10) return std::nullopt;
    value = value * 10 + digit;
  }
  return value;
}

bool same_ascii_case(std::wstring_view a, std::wstring_view b) noexcept {
  const auto lower = [](wchar_t c) { return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c; };
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [&](wchar_t x, wchar_t y) { return lower(x) == lower(y); });
}

// The container's newest complete committed version, if any. The recovery
// rule: a readable version is established before any older one is pruned. A
// broken newer directory keeps its number, not its priority. Removes what a
// crash left: unfinished versions, and versions older than the one found.
Current current(const Path& dir) {
  std::vector<Path> entries;
  if (const std::error_code ec = list(dir, entries)) return std::unexpected(ec);
  std::vector<u64> committed;
  u64 highest = 0;
  for (const Path& entry : entries) {
    const std::string file = lossy(entry.filename().native());
    if (const std::optional<u64> n = version_number(file)) {
      highest = std::max(highest, *n);
      std::error_code ec;
      const fs::file_status status = fs::symlink_status(entry, ec);
      if (ec) return std::unexpected(ec);
      if (status.type() == fs::file_type::directory) committed.push_back(*n);
    } else if (file.ends_with(".new") && version_number(std::string_view(file).substr(0, file.size() - 4))) {
      (void)remove_dir_all(entry);
    }
  }
  std::sort(committed.begin(), committed.end(), std::greater<u64>());
  for (usize i = 0; i < committed.size(); ++i) {
    Version version;
    version.dir = dir / std::format("v{}", committed[i]);
    version.highest = highest;
    const auto bytes = read_file(version.dir / kManifest);
    if (!bytes) {
      if (is_not_found(bytes.error())) continue;
      return std::unexpected(bytes.error());
    }
    auto names = detail::parse_manifest(*bytes);
    if (!names) continue;
    // A manifest cut at a string boundary parses with fewer blob names whose
    // files are here; the count, written before it, tells (upstream #5210).
    // No count: a version written before it, read as before.
    if (const auto count = read_file(version.dir / kBlobCount)) {
      if (*count != detail::blob_count(names->size() - 2)) continue;
    } else if (!is_not_found(count.error())) {
      return std::unexpected(count.error());
    }
    version.name = std::move((*names)[0]);
    version.display = std::move((*names)[1]);
    version.blobs.assign(std::make_move_iterator(names->begin() + 2), std::make_move_iterator(names->end()));
    // Another container's version in this folder is not this one's.
    const Path expected = detail::container_dir(Path(), version.name);
    if (!dir.has_filename() || !same_ascii_case(dir.filename().native(), expected.filename().native())) continue;
    bool complete = true;
    for (usize b = 0; b < version.blobs.size(); ++b) {
      std::error_code ec;
      const fs::file_status status = fs::status(version.blob(b), ec);
      if (status.type() == fs::file_type::not_found) {
        complete = false;
      } else if (ec) {
        return std::unexpected(ec);
      } else {
        complete = complete && status.type() == fs::file_type::regular;
      }
    }
    if (!complete) continue;
    for (usize old = i + 1; old < committed.size(); ++old) (void)remove_dir_all(dir / std::format("v{}", committed[old]));
    return std::optional<Version>(std::move(version));
  }
  if (highest == 0) return std::optional<Version>();
  // "no complete committed save version"
  return std::unexpected(std::make_error_code(std::errc::illegal_byte_sequence));
}

// The version of container `name` in `dir`; none for a missing container or
// another name that hashes alike.
Current current_named(const Path& dir, std::string_view name) {
  Current found = current(dir);
  if (!found) {
    if (is_not_found(found.error())) return std::optional<Version>();
    return found;
  }
  if (found->has_value() && (*found)->name != name) return std::optional<Version>();
  return found;
}

// A blob of a new version: new data, or the previous version's file.
struct NewBlob {
  std::string_view name;
  std::span<const u8> data;
  std::optional<Path> kept;
};

// Writes version `number` of the container in `dir` and commits it.
std::error_code commit(const Path& dir, u64 number, std::string_view name, std::string_view display,
                       std::span<const NewBlob> blobs) {
  const Path staged = dir / std::format("v{}.new", number);
  std::error_code ec;
  if (fs::exists(fs::symlink_status(staged, ec))) {
    if (const std::error_code removed = remove_dir_all(staged)) return removed;
  }
  ec.clear();
  fs::create_directories(staged, ec);
  if (ec) return ec;
  std::vector<std::string_view> names;
  names.reserve(blobs.size());
  for (usize i = 0; i < blobs.size(); ++i) {
    const NewBlob& blob = blobs[i];
    const Path path = staged / std::to_string(i);
    if (!blob.kept) {
      if (const std::error_code wrote = write_file(path, blob.data)) return wrote;
    } else {
      // Files are never changed in place, so sharing one is safe.
      std::error_code link;
      fs::create_hard_link(*blob.kept, path, link);
      if (link) {
        std::error_code copy;
        fs::copy_file(*blob.kept, path, fs::copy_options::overwrite_existing, copy);
        if (copy) return copy;
      }
    }
    names.push_back(blob.name);
  }
  if (const std::error_code wrote = write_file(staged / kBlobCount, detail::blob_count(names.size()))) return wrote;
  if (const std::error_code wrote = write_file(staged / kManifest, detail::manifest(name, display, names))) {
    return wrote;
  }
  return rename_over(staged, dir / std::format("v{}", number));
}

// Moves a container of the old layout (blob files named by encoded name, a
// `.display` file) into a committed version, then removes it.
std::optional<Path> migrate(const Path& root, const std::string& name, const Path& old) {
  Path dir = detail::container_dir(root, name);
  const Current existing = current_named(dir, name);
  if (!existing) return std::nullopt;
  const bool done = existing->has_value();  // a crash after the commit
  if (!done) {
    // Every blob is read or nothing is moved: a blob left out here would be
    // deleted with the old folder below, now or at a later open. What cannot
    // be read now (another program holds it) stays where it is.
    const auto refused = [&name](const Path& what, const std::error_code& ec) -> std::optional<Path> {
      LARP_LOG(Warn, "hle", "game save: not moved to the versioned layout yet", log_arg("container", name),
               log_arg("file", lossy(what.native())), log_arg("e", ec.message()));
      return std::nullopt;
    };
    std::string display;
    if (const auto bytes = read_file(old / L".display")) {
      const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
      // "stream did not contain valid UTF-8"
      if (!valid_utf8(text)) return refused(old / L".display", std::make_error_code(std::errc::illegal_byte_sequence));
      display = text;
    } else if (!is_not_found(bytes.error())) {
      return refused(old / L".display", bytes.error());
    }
    std::vector<Path> entries;
    if (list(old, entries)) return std::nullopt;
    std::vector<Blob> blobs;
    for (const Path& entry : entries) {
      const auto file = utf8(entry.filename().native(), true);
      if (!file) continue;
      auto blob = detail::decode(*file);
      if (!blob) continue;
      std::error_code ec;
      if (fs::symlink_status(entry, ec).type() == fs::file_type::directory) continue;
      auto data = read_file(entry);
      if (!data) return refused(entry, data.error());
      blobs.emplace_back(std::move(*blob), std::move(*data));
    }
    std::sort(blobs.begin(), blobs.end());
    std::vector<NewBlob> sources;
    sources.reserve(blobs.size());
    for (const Blob& blob : blobs) sources.push_back({blob.first, std::span<const u8>(blob.second), std::nullopt});
    if (commit(dir, 1, name, display, sources)) return std::nullopt;
  }
  if (remove_dir_all(old)) return std::nullopt;
  LARP_LOG(Debug, "hle", "game save: moved to the versioned layout", log_arg("container", name));
  return dir;
}

// The containers under a provider's root, by exact name; containers in the
// old one-file-per-blob layout are converted first.
std::vector<std::pair<std::string, Path>> containers(const Path& root) {
  std::vector<std::pair<std::string, Path>> out;
  std::vector<Path> entries;
  if (list(root, entries)) return out;
  for (const Path& path : entries) {
    std::error_code ec;
    if (!fs::is_directory(path, ec)) continue;
    const std::string file = lossy(path.filename().native());
    if (file.ends_with(".gone")) {
      std::error_code ignored;
      fs::remove_all(path, ignored);
    } else if (file.find('~') != std::string::npos) {
      Current found = current(path);
      if (found && found->has_value()) out.emplace_back(std::move((*found)->name), path);
    } else if (const auto name = detail::decode(file)) {
      if (auto dir = migrate(root, *name, path)) out.emplace_back(*name, std::move(*dir));
    }
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first < b.first;
    return a.second.compare(b.second) < 0;
  });
  // A crash after the move's commit and before the old folder went leaves
  // both: the container is still one.
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

u64 used_bytes(const Path& root) {
  u64 sum = 0;
  for (const auto& entry : containers(root)) {
    const Current found = current_named(entry.second, entry.first);
    if (found && found->has_value()) sum += (*found)->total();
  }
  return sum;
}

Hresult io_error(const Path& dir, const std::error_code& ec) {
  const std::string where = lossy(dir.native());
  const std::string why = ec.message();
  LARP_LOG(Warn, "hle", "game save: failed", log_arg("dir", where), log_arg("e", why));
  return ec == std::errc::no_space_on_device ? kOutOfLocalStorage : kNoAccess;
}

// The names a title passes (`count` strings, or all blobs if null).
std::optional<std::vector<std::string>> names_of(const char* const* names, u32 count) {
  if (names == nullptr) return std::nullopt;
  std::vector<std::string> out;
  out.reserve(count);
  for (u32 i = 0; i < count; ++i) out.push_back(xgameruntime::text(names[i]).value_or(std::string()));
  return out;
}

// A C string without interior NULs.
std::string cstring(std::string_view s) {
  std::string out(s);
  std::erase(out, '\0');
  return out;
}

// Calls `callback` with the information of each container (only the one
// named `only`, if given) until it returns false; never under our lock (it
// may call us).
void report(const Path& root, const std::string* only, void* context, ContainerCallback* callback) {
  struct Info {
    std::string name;
    std::string display;
    u32 blob_count;
    u64 total_size;
    i64 last_modified;
  };
  std::vector<Info> infos;
  {
    const std::lock_guard guard(g_saves);
    for (const auto& entry : containers(root)) {
      if (only != nullptr && entry.first != *only) continue;
      const Current found = current_named(entry.second, entry.first);
      if (!found || !found->has_value()) continue;
      const Version& v = **found;
      infos.push_back({cstring(v.name), cstring(v.display), static_cast<u32>(v.blobs.size()), v.total(),
                       modified_seconds(v.dir / kManifest)});
    }
  }
  for (const Info& i : infos) {
    ContainerInfo info{};
    info.name = i.name.c_str();
    info.display_name = i.display.c_str();
    info.blob_count = i.blob_count;
    info.total_size = i.total_size;
    info.last_modified = i.last_modified;
    info.needs_sync = false;
    if (!callback(&info, context)) break;
  }
}

// Identify our calls on a block: one per result shape.
const char kCalls[] = "larp.xgamesave";
const void* const kInit = &kCalls[0];
const void* const kQuotaCall = &kCalls[1];
const void* const kDelete = &kCalls[2];
const void* const kRead = &kCalls[3];
const void* const kSubmit = &kCalls[4];

// ---- the object's methods ----

Hresult initialize_async(const Object*, const void*, const char* config, bool, AsyncBlock* block) {
  const Path saves = runtime::title().saves();
  xasync::AsyncData result;
  if (!saves.has_relative_path() || saves.parent_path().empty()) {
    result = std::unexpected(kNoAccess);
  } else {
    const std::optional<std::string> id = xgameruntime::text(config);
    auto opened = detail::open_provider(saves, id ? std::optional<std::string_view>(*id) : std::nullopt);
    if (opened) {
      Provider* handle = new Provider(std::move(*opened));
      result = xasync::bytes(handle);
    } else {
      result = std::unexpected(opened.error());
    }
  }
  return xasync::finished_with(block, kInit, std::move(result));
}
Hresult initialize_result(const Object*, AsyncBlock* block, Provider** out) {
  return xasync::result(block, kInit, out);
}
void close_provider(const Object*, Provider* provider) { delete provider; }

Hresult quota_async(const Object*, const Provider* provider, AsyncBlock* block) {
  xasync::AsyncData result;
  if (provider == nullptr) {
    result = std::unexpected(xasync::kInvalidArg);
  } else {
    result = xasync::bytes(static_cast<i64>(provider->remaining()));
  }
  return xasync::finished_with(block, kQuotaCall, std::move(result));
}
Hresult quota_result(const Object*, AsyncBlock* block, i64* out) { return xasync::result(block, kQuotaCall, out); }

Hresult delete_async(const Object*, const Provider* provider, const char* name_in, AsyncBlock* block) {
  const std::optional<std::string> name = xgameruntime::text(name_in);
  Hresult hr = xasync::kInvalidArg;
  if (provider != nullptr && name) {
    hr = detail::valid_container(*name) ? detail::delete_container(provider->root, *name) : kInvalidContainerName;
  }
  return xasync::finished(block, kDelete, hr);
}
Hresult delete_result(const Object*, AsyncBlock* block) {
  return xasync::XAsyncGetResult(block, kDelete, 0, nullptr, nullptr);
}

// Reports the container if it exists; a missing one is no error, the
// callback just does not run.
Hresult container_info(const Object*, const Provider* provider, const char* name_in, void* context,
                       ContainerCallback* callback) {
  const std::optional<std::string> name = xgameruntime::text(name_in);
  if (provider == nullptr || !name || callback == nullptr) return xasync::kInvalidArg;
  if (!detail::valid_container(*name)) return kInvalidContainerName;
  report(provider->root, &*name, context, callback);
  return xgameruntime::kOk;
}

Hresult enumerate_containers(const Object*, const Provider* provider, void* context, ContainerCallback* callback) {
  if (provider == nullptr || callback == nullptr) return xasync::kInvalidArg;
  report(provider->root, nullptr, context, callback);
  return xgameruntime::kOk;
}

// The container exists once an update to it is submitted.
Hresult create_container(const Object*, const Provider* provider, const char* name_in, Container** out) {
  const std::optional<std::string> name = xgameruntime::text(name_in);
  if (provider == nullptr || !name) return xasync::kInvalidArg;
  if (!detail::valid_container(*name)) return kInvalidContainerName;
  if (out == nullptr) return xasync::kInvalidArg;
  return xgameruntime::put(out, new Container{*name, detail::container_dir(provider->root, *name)});
}
void close_container(const Object*, Container* container) { delete container; }

Hresult enumerate_blobs(const Object*, const Container* container, const char* prefix_in, void* context,
                        BlobCallback* callback) {
  if (container == nullptr || callback == nullptr) return xasync::kInvalidArg;
  const std::string prefix = xgameruntime::text(prefix_in).value_or(std::string());
  std::vector<std::pair<std::string, u64>> blobs;
  {
    const std::lock_guard guard(g_saves);
    const Current found = current_named(container->dir, container->name);
    if (found && found->has_value()) blobs = (*found)->sizes();
  }
  for (const auto& blob : blobs) {
    if (!blob.first.starts_with(prefix)) continue;
    const std::string name = cstring(blob.first);
    BlobInfo info{};
    info.name = name.c_str();
    info.size = static_cast<u32>(blob.second);
    if (!callback(&info, context)) break;
  }
  return xgameruntime::kOk;
}

Hresult read_blobs(const Object*, const Container* container, const char* const* blob_names, u32* count, usize size,
                   u8* out) {
  if (container == nullptr) return xasync::kInvalidArg;
  const u32 wanted = count != nullptr ? *count : 0;
  const auto blobs = detail::read(*container, names_of(blob_names, wanted));
  if (!blobs) return blobs.error();
  const std::vector<u8> bytes = detail::layout(*blobs, reinterpret_cast<usize>(out));
  if (out == nullptr || size < bytes.size()) return kBufferTooSmall;
  if (!bytes.empty()) std::memcpy(out, bytes.data(), bytes.size());
  return xgameruntime::put(count, static_cast<u32>(blobs->size()));
}

// Read at once; the result holds the layout with pointers relative to the
// title's buffer, fixed up when the title takes it.
Hresult read_async(const Object*, const Container* container, const char* const* blob_names, u32 count,
                   AsyncBlock* block) {
  xasync::AsyncData result;
  if (container == nullptr) {
    result = std::unexpected(xasync::kInvalidArg);
  } else if (const auto blobs = detail::read(*container, names_of(blob_names, count))) {
    result = detail::layout(*blobs, 0);
  } else {
    result = std::unexpected(blobs.error());
  }
  return xasync::finished_with(block, kRead, std::move(result));
}
Hresult read_result(const Object*, AsyncBlock* block, usize size, u8* out, u32* count) {
  usize used = 0;
  const Hresult hr = xasync::XAsyncGetResult(block, kRead, size, out, &used);
  // The documented error for a small buffer; the result stays for a retry
  // with a larger one.
  if (hr == xasync::kNotSufficientBuffer) return kBufferTooSmall;
  if (hr < 0) return hr;
  // The first name follows the blob array, so its offset gives the count.
  usize blobs = 0;
  if (used != 0) {
    usize first = 0;
    std::memcpy(&first, out, sizeof first);
    blobs = first / kBlob;
  }
  const usize base = reinterpret_cast<usize>(out);
  for (usize i = 0; i < blobs; ++i) {
    for (const usize field : {usize{0}, usize{16}}) {
      usize p = 0;
      std::memcpy(&p, out + i * kBlob + field, sizeof p);
      p += base;
      std::memcpy(out + i * kBlob + field, &p, sizeof p);
    }
  }
  return xgameruntime::put(count, static_cast<u32>(blobs));
}

Hresult create_update(const Object*, const Container* container, const char* display, Update** out) {
  if (container == nullptr) return xasync::kInvalidArg;
  if (out == nullptr) return xasync::kInvalidArg;
  return xgameruntime::put(out, new Update{container->name, container->dir, xgameruntime::text(display), {}});
}
void close_update(const Object*, Update* update) { delete update; }

Hresult write_blob(const Object*, Update* update, const char* name_in, const u8* data, usize size) {
  std::optional<std::string> name = xgameruntime::text(name_in);
  if (update == nullptr || !name) return xasync::kInvalidArg;
  if (name->empty() || (data == nullptr && size > 0)) return xasync::kInvalidArg;
  if (size > kMaxUpdate) return kUpdateTooBig;
  std::vector<u8> bytes;
  if (size != 0) bytes.assign(data, data + size);
  update->changes.emplace_back(std::move(*name), std::move(bytes));
  return xgameruntime::kOk;
}

Hresult delete_blob(const Object*, Update* update, const char* name_in) {
  std::optional<std::string> name = xgameruntime::text(name_in);
  if (update == nullptr || !name || name->empty()) return xasync::kInvalidArg;
  update->changes.emplace_back(std::move(*name), std::nullopt);
  return xgameruntime::kOk;
}

Hresult submit_async(const Object*, const Update* update, AsyncBlock* block) {
  const Hresult hr = update != nullptr ? update->submit() : xasync::kInvalidArg;
  return xasync::finished(block, kSubmit, hr);
}
Hresult submit_result(const Object*, AsyncBlock* block) {
  return xasync::XAsyncGetResult(block, kSubmit, 0, nullptr, nullptr);
}

const xgameruntime::Methods<30> kVtable{{
    LARP_HLE_MISSING(0),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_SLOT(xgameruntime::add_ref),
    LARP_HLE_MISSING(3),                  // 0x18 initialize (blocking)
    LARP_HLE_SLOT(initialize_async),      // 0x20
    LARP_HLE_SLOT(initialize_result),     // 0x28
    LARP_HLE_SLOT(close_provider),        // 0x30
    LARP_HLE_MISSING(7),                  // 0x38 remaining quota (blocking)
    LARP_HLE_SLOT(quota_async),           // 0x40
    LARP_HLE_SLOT(quota_result),          // 0x48
    LARP_HLE_MISSING(10),                 // 0x50 delete (blocking)
    LARP_HLE_SLOT(delete_async),          // 0x58
    LARP_HLE_SLOT(delete_result),         // 0x60
    LARP_HLE_SLOT(container_info),        // 0x68
    LARP_HLE_SLOT(enumerate_containers),  // 0x70
    LARP_HLE_MISSING(15),                 // 0x78 by name prefix
    LARP_HLE_SLOT(create_container),      // 0x80
    LARP_HLE_SLOT(close_container),       // 0x88
    LARP_HLE_MISSING(18),                 // 0x90 all blob info
    LARP_HLE_SLOT(enumerate_blobs),       // 0x98 by name prefix
    LARP_HLE_SLOT(read_blobs),            // 0xa0
    LARP_HLE_SLOT(read_async),            // 0xa8
    LARP_HLE_SLOT(read_result),           // 0xb0
    LARP_HLE_SLOT(create_update),         // 0xb8
    LARP_HLE_SLOT(close_update),          // 0xc0
    LARP_HLE_SLOT(write_blob),            // 0xc8
    LARP_HLE_SLOT(delete_blob),           // 0xd0
    LARP_HLE_MISSING(27),                 // 0xd8 submit (blocking)
    LARP_HLE_SLOT(submit_async),          // 0xe0
    LARP_HLE_SLOT(submit_result),         // 0xe8
}};

}  // namespace

const xgameruntime::Object object{kVtable.slots, "game save"};

std::span<const xgameruntime::Interface> interfaces() noexcept {
  static const xgameruntime::Interface kInterfaces[] = {
      {kProvider, kProvider, &object},
      {kProvider, kIid2026, &object},
  };
  return kInterfaces;
}

namespace detail {

std::string file_name(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (const char c : name) {
    const u8 b = static_cast<u8>(c);
    const bool plain =
        (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '-' || b == '_';
    if (plain) {
      out.push_back(c);
    } else {
      static constexpr char kHex[] = "0123456789ABCDEF";
      out.push_back('%');
      out.push_back(kHex[b >> 4]);
      out.push_back(kHex[b & 15]);
    }
  }
  return out;
}

std::optional<std::string> decode(std::string_view file) {
  if (file.find('.') != std::string_view::npos) return std::nullopt;
  std::string out;
  for (usize i = 0; i < file.size(); ++i) {
    if (file[i] != '%') {
      out.push_back(file[i]);
      continue;
    }
    if (file.size() - i < 3) return std::nullopt;
    const char a = file[i + 1];
    const int lo = hex_digit(file[i + 2]);
    if (lo < 0) return std::nullopt;
    int value = lo;
    if (a != '+') {  // the Rust's integer parser takes a leading `+`
      const int hi = hex_digit(a);
      if (hi < 0) return std::nullopt;
      value = hi * 16 + lo;
    }
    out.push_back(static_cast<char>(static_cast<u8>(value)));
    i += 2;
  }
  if (!valid_utf8(out)) return std::nullopt;
  return out;
}

Path container_dir(const Path& root, std::string_view name) {
  u64 hash = 0xcbf2'9ce4'8422'2325ull;
  for (const char c : name) hash = (hash ^ static_cast<u8>(c)) * 0x100'0000'01b3ull;
  std::string readable = file_name(name);
  if (readable.size() > kReadable) readable.resize(kReadable);  // ASCII only
  return root / std::format("{}~{:016x}", readable, hash);
}

bool valid_container(std::string_view name) noexcept {
  const auto alnum = [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  };
  const usize slash = name.rfind('/');
  const std::string_view path = slash == std::string_view::npos ? std::string_view() : name.substr(0, slash);
  const std::string_view file = slash == std::string_view::npos ? name : name.substr(slash + 1);
  if (name.size() > 256) return false;
  for (const char c : path) {
    if (!alnum(c) && c != '_' && c != '/') return false;
  }
  if (file.empty() || file.back() == '.' || file.find("..") != std::string_view::npos) return false;
  for (const char c : file) {
    if (!alnum(c) && c != '_' && c != '.' && c != '-') return false;
  }
  return true;
}

std::vector<u8> manifest(std::string_view name, std::string_view display, std::span<const std::string_view> blobs) {
  std::vector<u8> out;
  const auto add = [&out](std::string_view s) {
    const u32 len = static_cast<u32>(s.size());
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(len >> shift));
    out.insert(out.end(), s.begin(), s.end());
  };
  add(name);
  add(display);
  for (const std::string_view blob : blobs) add(blob);
  return out;
}

std::vector<u8> blob_count(usize count) {
  const u32 n = static_cast<u32>(count);
  return {static_cast<u8>(n), static_cast<u8>(n >> 8), static_cast<u8>(n >> 16), static_cast<u8>(n >> 24)};
}

std::optional<std::vector<std::string>> parse_manifest(std::span<const u8> bytes) {
  std::vector<std::string> out;
  std::span<const u8> rest = bytes;
  while (!rest.empty()) {
    if (rest.size() < 4) return std::nullopt;
    const usize len = usize{rest[0]} | (usize{rest[1]} << 8) | (usize{rest[2]} << 16) | (usize{rest[3]} << 24);
    rest = rest.subspan(4);
    if (rest.size() < len) return std::nullopt;
    std::string text(reinterpret_cast<const char*>(rest.data()), len);
    if (!valid_utf8(text)) return std::nullopt;
    out.push_back(std::move(text));
    rest = rest.subspan(len);
  }
  if (out.size() < 2) return std::nullopt;
  return out;
}

std::optional<Hresult> no_room(u64 written, u64 replaced, u64 used, u64 free) noexcept {
  const u64 left = kQuota > used ? kQuota - used : 0;
  if (written > left + replaced) return kQuotaExceeded;
  if (written > free) return kOutOfLocalStorage;
  return std::nullopt;
}

std::vector<u8> layout(std::span<const Blob> blobs, usize base) {
  std::vector<u8> out(blobs.size() * kBlob);
  for (usize i = 0; i < blobs.size(); ++i) {
    const std::string& name = blobs[i].first;
    const std::vector<u8>& data = blobs[i].second;
    const u64 name_at = base + out.size();
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(0);
    const u64 data_at = base + out.size();
    out.insert(out.end(), data.begin(), data.end());
    const u32 size = static_cast<u32>(data.size());
    u8* entry = out.data() + i * kBlob;
    std::memcpy(entry, &name_at, 8);
    std::memcpy(entry + 8, &size, 4);
    std::memcpy(entry + 16, &data_at, 8);
  }
  return out;
}

std::expected<Provider, Hresult> open_provider(const Path& saves, std::optional<std::string_view> config) {
  // An empty id as a folder name would be the user's folder itself, where
  // the other configurations' folders are.
  const std::string_view id = config && !config->empty() ? *config : std::string_view("default");
  Provider provider;
  provider.root = saves / std::format("{:016X}", static_cast<u64>(xuser::kXuid)) / file_name(id);
  std::error_code ec;
  fs::create_directories(provider.root, ec);
  if (ec) return std::unexpected(kNoAccess);
  const std::lock_guard guard(g_saves);
  (void)containers(provider.root);  // converts old containers now
  return provider;
}

u64 Provider::remaining() const {
  const std::lock_guard guard(g_saves);
  const u64 used = used_bytes(root);
  return std::min(kQuota > used ? kQuota - used : u64{0}, storage::disk_free(root));
}

Hresult Update::submit() const {
  const std::lock_guard guard(g_saves);
  std::optional<Version> cur;
  {
    Current found = current(dir);
    if (found) {
      cur = std::move(*found);
    } else if (!is_not_found(found.error())) {
      return io_error(dir, found.error());
    }
  }
  // Another container's name hashes alike: never mix the two.
  if (cur && cur->name != name) return kNoAccess;
  // The blobs after the update: name -> new data or the kept file.
  std::vector<NewBlob> blobs;
  if (cur) {
    for (usize i = 0; i < cur->blobs.size(); ++i) blobs.push_back({cur->blobs[i], {}, cur->blob(i)});
  }
  for (const auto& change : changes) {
    const std::string& changed = change.first;
    std::erase_if(blobs, [&changed](const NewBlob& b) { return b.name == changed; });
    if (change.second) blobs.push_back({changed, std::span<const u8>(*change.second), std::nullopt});
  }
  std::stable_sort(blobs.begin(), blobs.end(), [](const NewBlob& a, const NewBlob& b) { return a.name < b.name; });
  usize written = 0;
  for (const NewBlob& blob : blobs) {
    if (!blob.kept) written += blob.data.size();
  }
  if (written > kMaxUpdate) return kUpdateTooBig;
  u64 replaced = 0;
  if (cur) {
    for (const auto& entry : cur->sizes()) {
      const bool is_changed = std::any_of(changes.begin(), changes.end(),
                                          [&entry](const auto& change) { return change.first == entry.first; });
      if (is_changed) replaced += entry.second;
    }
  }
  const Path root = dir.has_parent_path() ? dir.parent_path() : dir;
  const u64 free = storage::disk_free(root);
  if (const auto hr = no_room(static_cast<u64>(written), replaced, used_bytes(root), free)) return *hr;
  std::string_view shown;
  if (display) {
    shown = *display;
  } else if (cur) {
    shown = cur->display;
  }
  if (cur && cur->highest == ~u64{0}) return kNoAccess;
  const u64 number = cur ? cur->highest + 1 : 1;
  if (const std::error_code ec = commit(dir, number, name, shown, blobs)) return io_error(dir, ec);
  // The old version is garbage now; a crash here leaves it for later.
  if (cur) {
    std::error_code ignored;
    fs::remove_all(cur->dir, ignored);
  }
  return xgameruntime::kOk;
}

Hresult delete_container(const Path& root, std::string_view name) {
  const std::lock_guard guard(g_saves);
  const Path dir = container_dir(root, name);
  const Current found = current_named(dir, name);
  if (!found) return io_error(dir, found.error());
  if (!found->has_value()) return xgameruntime::kOk;
  Path gone = dir;
  gone.replace_extension(L"gone");
  std::error_code ignored;
  fs::remove_all(gone, ignored);
  if (const std::error_code ec = rename_over(dir, gone)) return io_error(dir, ec);
  fs::remove_all(gone, ignored);
  return xgameruntime::kOk;
}

std::expected<std::vector<Blob>, Hresult> read(const Container& container,
                                               std::optional<std::vector<std::string>> names) {
  const std::lock_guard guard(g_saves);
  const Current found = current_named(container.dir, container.name);
  if (!found) return std::unexpected(io_error(container.dir, found.error()));
  if (!found->has_value()) return std::unexpected(kBlobNotFound);
  const Version& version = **found;
  std::vector<std::string> wanted = names ? std::move(*names) : version.blobs;
  std::vector<Blob> out;
  out.reserve(wanted.size());
  for (std::string& name : wanted) {
    const auto at = std::find(version.blobs.begin(), version.blobs.end(), name);
    if (at == version.blobs.end()) return std::unexpected(kBlobNotFound);
    auto data = read_file(version.blob(static_cast<usize>(at - version.blobs.begin())));
    if (!data) return std::unexpected(io_error(container.dir, data.error()));
    out.emplace_back(std::move(name), std::move(*data));
  }
  return out;
}

}  // namespace detail

}  // namespace larp::hle::xgamesave

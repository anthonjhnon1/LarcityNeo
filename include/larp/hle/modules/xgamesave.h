// XGameSave: the user's game saves, kept on the host under the title's data
// directory, next to persistent local storage (`runtime::Title::saves`),
// never in the cache (port of larp-hle modules/xgamesave.rs). A provider is
// a folder per user and service configuration, a container a folder in it.
//
// An update is all or nothing, as documented: each one writes a complete new
// version of the container (`v<N>.new/`, unchanged blobs hard-linked from
// the previous version), flushed to disk, and one directory rename commits
// it (`v<N>`); the highest committed version is the container. A crash
// leaves the old version or the new one, never a mix; leftovers are removed
// on sight. Deleting a container renames it away first.
//
// Names are exact: a version's `manifest` holds the container's name, its
// display name and the blob names (blob `i` is the file `i`), so case,
// characters the host forbids, reserved device names and length never reach
// a file name. Beside it, `blobs` holds the number of blob names (u32 LE),
// written first: a manifest that lost its tail can still parse, with fewer
// names, and the count tells it from a whole one; a version without the file
// (written before it) is read as before. A container's folder is its name
// made safe (and shortened) plus a hash of the exact name, so names differing
// only in case get different folders. Offline there is no cloud copy, so
// nothing ever needs a sync.
#pragma once

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/modules/xgameruntime.h"

namespace larp::hle::xgamesave {

using xgameruntime::Hresult;

inline constexpr xgameruntime::Guid kProvider{0x704c3f58, 0xe629, 0x4cc2, {0xb1, 0x97, 0x30, 0x51, 0x1b, 0x99, 0x6f, 0xe2}};
// As the title (2026) asks for it; every slot it calls takes the public
// API's arguments in the same order as under the provider's own id (older
// titles).
inline constexpr xgameruntime::Guid kIid2026{0x1bfff3af, 0xf14a, 0x40a3, {0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9}};

// The public API's error codes.
inline constexpr Hresult kInvalidContainerName = static_cast<Hresult>(0x80830001u);
inline constexpr Hresult kNoAccess = static_cast<Hresult>(0x80830002u);
inline constexpr Hresult kOutOfLocalStorage = static_cast<Hresult>(0x80830003u);
inline constexpr Hresult kUpdateTooBig = static_cast<Hresult>(0x80830005u);
inline constexpr Hresult kQuotaExceeded = static_cast<Hresult>(0x80830006u);
inline constexpr Hresult kBufferTooSmall = static_cast<Hresult>(0x80830007u);
inline constexpr Hresult kBlobNotFound = static_cast<Hresult>(0x80830008u);

struct ContainerInfo {
  const char* name;
  const char* display_name;
  u32 blob_count;
  u64 total_size;
  i64 last_modified;
  bool needs_sync;
};
static_assert(sizeof(ContainerInfo) == 48);

struct BlobInfo {
  const char* name;
  u32 size;
};
static_assert(sizeof(BlobInfo) == 16);

using ContainerCallback = bool(const ContainerInfo* info, void* context);
using BlobCallback = bool(const BlobInfo* info, void* context);

extern const xgameruntime::Object object;
[[nodiscard]] std::span<const xgameruntime::Interface> interfaces() noexcept;

// The save store itself; the handles titles hold point at these.
namespace detail {

// A blob's name and data.
using Blob = std::pair<std::string, std::vector<u8>>;

struct Provider {
  Path root;
  // Quota left, or less if the host disk is fuller.
  [[nodiscard]] u64 remaining() const;
};

struct Container {
  std::string name;
  Path dir;
};

struct Update {
  std::string name;
  Path dir;
  std::optional<std::string> display;
  // Blob writes (data) and deletions (none), in order.
  std::vector<std::pair<std::string, std::optional<std::vector<u8>>>> changes;

  // Applies the update as one new version of the container.
  [[nodiscard]] Hresult submit() const;
};

// `name` as a file name: letters, digits, `-` and `_` stay, every other byte
// becomes `%XX`. The result never contains a dot.
[[nodiscard]] std::string file_name(std::string_view name);
// The name behind a file name from file_name(); none for other files.
[[nodiscard]] std::optional<std::string> decode(std::string_view file);
// The container's folder: its name made safe, cut short, then `~` and a hash
// of the exact name (64-bit FNV-1a, stable across builds).
[[nodiscard]] Path container_dir(const Path& root, std::string_view name);
// Documented: the path part (up to the last `/`) letters, digits, `_` and
// `/`; the file part letters, digits, `_`, `.` and `-`, not empty, not
// ending in `.`, no `..`; 256 characters at most.
[[nodiscard]] bool valid_container(std::string_view name) noexcept;
// The manifest: length-prefixed strings (u32 LE): container name, display
// name, then each blob name.
[[nodiscard]] std::vector<u8> manifest(std::string_view name, std::string_view display,
                                       std::span<const std::string_view> blobs);
[[nodiscard]] std::optional<std::vector<std::string>> parse_manifest(std::span<const u8> bytes);
// The `blobs` file beside a manifest of `count` blob names: the count, u32 LE.
[[nodiscard]] std::vector<u8> blob_count(usize count);
// Why an update writing `written` bytes, `replaced` of them over blobs it
// replaces, does not fit: past the per-user quota (`used` bytes kept), or
// past the host disk's `free` bytes.
[[nodiscard]] std::optional<Hresult> no_room(u64 written, u64 replaced, u64 used, u64 free) noexcept;
// Blobs laid out as the title reads them: the blob array (name, size, data:
// 24 bytes each), then each name (NUL-terminated) and its data, with
// pointers `base` plus offset.
[[nodiscard]] std::vector<u8> layout(std::span<const Blob> blobs, usize base);

// The provider for the only user and `config` (the service configuration
// id), under `saves`. An empty id names no configuration, like none.
[[nodiscard]] std::expected<Provider, Hresult> open_provider(const Path& saves,
                                                             std::optional<std::string_view> config);
// Deletes a container: renamed away (one step), then removed.
[[nodiscard]] Hresult delete_container(const Path& root, std::string_view name);
// Reads the named blobs (all of them for none) of a container.
[[nodiscard]] std::expected<std::vector<Blob>, Hresult> read(const Container& container,
                                                             std::optional<std::vector<std::string>> names);

}  // namespace detail

}  // namespace larp::hle::xgamesave

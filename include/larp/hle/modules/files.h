// Virtual drives over host folders (port of larp-hle modules/files.rs): on
// the console, title storage is a drive of its own, and titles build paths
// on that assumption.
//
// Every title import that takes a path is bound here. A path on a virtual
// drive (`X:\..`, `X:/..`, `X:`, `\\?\X:\..`) is rewritten to the host
// folder behind it and handed to the host's own function; any other path
// goes to the host unchanged. A rewritten narrow path goes to the host's
// wide twin, so host folders outside the ANSI code page work; never to our
// wide wrapper, which would rewrite the host path a second time when its
// drive letter is mounted too. Letters are chosen among those the host does
// not use, so no host drive is hidden.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/hle/registry.h"

namespace larp::hle::files {

// Gives the host folder `root` a drive letter (the same one if it already
// has one): the highest letter neither the host nor another mount uses.
std::optional<char> mount(const Path& root);

// Gives the host folder `root` a drive letter the console fixes (titles open
// their package as `G:\..` and temporary files as `T:\..`). A host drive of
// that letter is hidden from the title.
void mount_at(char letter, const Path& root);

// The host path for `path` if it is on a virtual drive.
[[nodiscard]] std::optional<std::wstring> translate(std::wstring_view path);

namespace detail {
// The highest letter of D..Z that is neither a host drive (bit n of
// `host_drives` is letter 'A'+n, as GetLogicalDrives) nor in `mounted`.
[[nodiscard]] std::optional<char> pick_letter(u32 host_drives, std::wstring_view mounted) noexcept;
// A narrow path (ANSI code page, as the host decodes it) on a virtual drive,
// as a wide host path.
[[nodiscard]] std::optional<std::wstring> narrow_host_path(const char* path);
// `tail` (what follows `X:` in the title's path) against the host `root` of
// its drive. `is_verbatim`: the title's path had the `\\?\` prefix; then, and
// from the long-path length on (the separator put in counted), the result
// has that form, with `/`, `.` and `..` resolved here (`..` stops at the
// root). A shorter path is the root and the tail as they are, unless the
// tail has a `.` or `..` component: those are resolved here as well (the
// release leaves them to the host, which climbs above the root), and the
// result keeps the root's own form while it is short.
[[nodiscard]] std::wstring rewrite_with_root(std::wstring_view root, bool is_verbatim, std::wstring_view tail);
// The bytes an `fread` of `count` items of `size` asks for, or none where the
// product overflows (upstream #4945).
[[nodiscard]] std::optional<usize> fread_total(usize size, usize count) noexcept;
}  // namespace detail

// kernel32 and its file API sets.
void* CreateFileW(const wchar_t* path, u32 access, u32 share, const void* security, u32 disposition, u32 flags,
                  void* templ);
void* CreateFileA(const char* path, u32 access, u32 share, const void* security, u32 disposition, u32 flags,
                  void* templ);
// Used by Bink.
void* CreateFile2(const wchar_t* path, u32 access, u32 share, u32 disposition, const void* params);
i32 DeleteFileA(const char* path);
i32 DeleteFileW(const wchar_t* path);
i32 RemoveDirectoryW(const wchar_t* path);
i32 SetFileAttributesW(const wchar_t* path, u32 attributes);
u32 GetFileAttributesA(const char* path);
i32 CreateDirectoryW(const wchar_t* path, const void* security);
i32 GetFileAttributesExW(const wchar_t* path, i32 level, void* info);
u32 GetFileAttributesW(const wchar_t* path);
i32 GetDiskFreeSpaceExW(const wchar_t* path, u64* available, u64* total, u64* free_bytes);
// Wants a volume root: a virtual drive answers for the host volume its
// folder is on.
i32 GetDiskFreeSpaceW(const wchar_t* root, u32* sectors_per_cluster, u32* bytes_per_sector, u32* free_clusters,
                      u32* clusters);
void* FindFirstFileW(const wchar_t* path, void* data);
void* FindFirstFileExW(const wchar_t* path, i32 level, void* data, i32 search, void* filter, u32 flags);
i32 MoveFileExW(const wchar_t* from, const wchar_t* to, u32 flags);
i32 SetCurrentDirectoryA(const char* path);

// Kernel reads into title memory: the destination is opened for the GPU
// layer first, and its consumers are told once the bytes are in.
i32 ReadFile(void* file, u8* buffer, u32 len, u32* read, void* overlapped);

// The C runtime (ucrtbase, which the title's CRT imports bind to).
void* _wfopen(const wchar_t* path, const wchar_t* mode);
i32 _wfopen_s(void** out, const wchar_t* path, const wchar_t* mode);
void* _wfsopen(const wchar_t* path, const wchar_t* mode, i32 share);
// Reads beside and copies in from user mode (see the definition).
usize fread(u8* buffer, usize size, usize count, void* stream);
void* fopen(const char* path, const char* mode);
i32 fopen_s(void** out, const char* path, const char* mode);
// `_open(path, flags[, mode])` is variadic; on x64 the optional integer
// travels in the same register either way, so it is passed on as is.
i32 _open(const char* path, i32 flags, i32 mode);
// See _open; used by libHttpClient.
i32 _wopen(const wchar_t* path, i32 flags, i32 mode);
i32 _wstat64(const wchar_t* path, void* stat);
i32 _stat64i32(const char* path, void* stat);
i32 remove(const char* path);
i32 _wchmod(const wchar_t* path, i32 mode);
i32 _wutime64(const wchar_t* path, void* times);

[[nodiscard]] HleModule module();

}  // namespace larp::hle::files

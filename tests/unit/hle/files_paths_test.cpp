// larp-hle files.h: `.` and `..` in a title's path are resolved against the
// virtual drive's folder, so no path of a virtual drive names anything above
// it. The release does this for its long (`\\?\`) form only; this goes
// beyond it for every path (larpcity-neo#6, whose two tests come first).
// Each test mounts drive Q itself: none goes by what another left there.
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <windows.h>

#include "check.h"
#include "larp/hle/modules/files.h"

using namespace larp;

namespace {

constexpr const wchar_t* kStorage = L"C:\\larp-test\\storage";

// Whether the host, cleaning `path` up as it does for every path that is
// not `\\?\`, ends inside `root`.
bool host_stays_in(std::wstring_view root, const std::wstring& path) {
  wchar_t full[1024] = {};
  const DWORD n = GetFullPathNameW(path.c_str(), 1024, full, nullptr);
  if (n == 0 || n >= 1024) return false;
  const std::wstring_view got(full, n);
  return got.starts_with(root) && (got.size() == root.size() || got[root.size()] == L'\\' || root.back() == L'\\');
}

}  // namespace

TEST(virtual_drive_parent_stays_at_mount_root) {
  hle::files::mount_at('Q', kStorage);
  CHECK(hle::files::translate(L"Q:\\..\\outside.txt") == L"C:\\larp-test\\storage\\outside.txt");
  CHECK(hle::files::translate(L"Q:\\dir\\..\\..\\outside.txt") == L"C:\\larp-test\\storage\\outside.txt");
  CHECK(hle::files::translate(L"\\\\?\\Q:\\dir\\..\\..\\outside.txt") == L"\\\\?\\C:\\larp-test\\storage\\outside.txt");
}

TEST(virtual_drive_on_host_root_keeps_absolute_root) {
  hle::files::mount_at('Q', L"C:\\");
  CHECK(hle::files::translate(L"\\\\?\\Q:\\") == L"\\\\?\\C:\\");
  // The short form too: the root directory, never the bare `C:` (the
  // working folder of that drive).
  CHECK(hle::files::translate(L"Q:\\..") == L"C:\\");
  CHECK(hle::files::translate(L"Q:..") == L"C:\\");
  CHECK(hle::files::translate(L"Q:\\..\\x") == L"C:\\x");
  CHECK(hle::files::translate(L"Q:\\.\\x\\..\\..\\y\\") == L"C:\\y\\");
}

// `X:name` is relative to the drive's folder, and so is `X:..\name`.
TEST(virtual_drive_parent_in_a_drive_relative_path) {
  hle::files::mount_at('Q', kStorage);
  const std::wstring root = kStorage;
  CHECK(hle::files::translate(L"Q:..\\x") == root + L"\\x");
  CHECK(hle::files::translate(L"Q:..") == root);
  CHECK(hle::files::translate(L"Q:.") == root);
  CHECK(hle::files::translate(L"Q:.\\x") == root + L"\\x");
  CHECK(hle::files::translate(L"Q:a\\..\\..\\..\\x") == root + L"\\x");
  CHECK(hle::files::translate(L"q:../x") == root + L"\\x");
}

TEST(virtual_drive_parent_with_forward_slashes) {
  hle::files::mount_at('Q', kStorage);
  const std::wstring root = kStorage;
  CHECK(hle::files::translate(L"Q:/../x") == root + L"\\x");
  CHECK(hle::files::translate(L"Q:/a/../../x") == root + L"\\x");
  CHECK(hle::files::translate(L"Q:/a/./b") == root + L"\\a\\b");
  CHECK(hle::files::translate(L"Q:\\a/..\\..//x") == root + L"\\x");
  // The separator a folder's path ends with is kept, as the host keeps it.
  CHECK(hle::files::translate(L"Q:/a/../b/") == root + L"\\b\\");
  CHECK(hle::files::translate(L"Q:\\a\\..\\") == root + L"\\");
  CHECK(hle::files::translate(L"Q:\\a\\..") == root);
  CHECK(hle::files::translate(L"\\\\?\\Q:/a/../../x") == L"\\\\?\\" + root + L"\\x");
}

// The host takes dots and spaces off the end of a name, and a name of dots
// and spaces is to it no `..`: such a path goes to the host as it is, and
// the host stays in the folder. Only `.` and `..` themselves are resolved.
TEST(virtual_drive_trailing_dots_and_spaces) {
  hle::files::mount_at('Q', kStorage);
  const std::wstring root = kStorage;
  for (const std::wstring_view tail :
       {L"\\.. \\x", L"\\..  ", L"\\.. ", L"\\...", L"\\...\\x", L"\\. \\x", L"\\.. .", L"\\ ..\\x", L"\\ ..", L"\\....",
        L"\\a..b\\c", L"\\.hidden\\x", L"\\x..", L"\\..x", L"\\x.", L"\\x. ", L"\\dir.\\y"}) {
    const std::wstring title = L"Q:" + std::wstring(tail);
    const auto host = hle::files::translate(title);
    REQUIRE(host.has_value());
    CHECK(*host == root + std::wstring(tail));
    CHECK(host_stays_in(root, *host));
  }
  // With a `..` before it, the name's own dots and spaces are still the host's to take off.
  CHECK(hle::files::translate(L"Q:\\a\\..\\file. ") == root + L"\\file. ");
  CHECK(hle::files::translate(L"Q:\\..\\.. \\x") == root + L"\\.. \\x");
  CHECK(hle::files::translate(L"Q:\\..\\...") == root + L"\\...");
  for (const wchar_t* title : {L"Q:\\..\\.. \\x", L"Q:\\..\\...", L"Q:\\..\\.. ", L"Q:\\a\\..\\..\\ ..", L"Q:..\\.. ."}) {
    const auto host = hle::files::translate(title);
    REQUIRE(host.has_value());
    CHECK(host_stays_in(root, *host));
  }
}

// Every way of writing `..` ends inside the folder as the host reads it.
TEST(virtual_drive_no_path_leaves_its_folder) {
  hle::files::mount_at('Q', kStorage);
  const std::wstring root = kStorage;
  for (const wchar_t* title :
       {L"Q:\\..", L"Q:\\..\\", L"Q:\\..\\..\\..\\Windows\\win.ini", L"Q:/../../x", L"Q:..\\..\\x", L"Q:\\a\\b\\..\\..\\..\\x",
        L"Q:\\.\\..\\x", L"Q:\\a\\..\\..\\.\\..\\x", L"Q:\\\\..\\\\x", L"Q:\\a\\\\..\\\\..\\\\x"}) {
    const auto host = hle::files::translate(title);
    REQUIRE(host.has_value());
    CHECK(host_stays_in(root, *host));
    CHECK(host->find(L"..") == std::wstring::npos);
  }
  // A path of a drive that is not mounted is not looked at.
  CHECK(!hle::files::translate(L"1:\\..\\x").has_value());
}

// The forms of the result: short for a short path whatever the root's kind,
// `\\?\` from the long-path length on and for a root that has that form.
TEST(virtual_drive_parent_rewrite_forms) {
  using hle::files::detail::rewrite_with_root;
  const std::wstring root = L"C:\\Games\\Title";
  CHECK(rewrite_with_root(root, false, L"\\a\\..\\b/./c") == L"C:\\Games\\Title\\b\\c");
  CHECK(rewrite_with_root(root, false, L"\\..\\..\\escape") == L"C:\\Games\\Title\\escape");
  CHECK(rewrite_with_root(root, false, L"..") == L"C:\\Games\\Title");
  // A network folder keeps its own short form.
  CHECK(rewrite_with_root(L"\\\\server\\share\\Title", false, L"\\..\\data\\file.bin") ==
        L"\\\\server\\share\\Title\\data\\file.bin");
  CHECK(rewrite_with_root(L"\\\\server\\share\\Title", false, L"\\data\\..\\") == L"\\\\server\\share\\Title\\");
  // A root already verbatim stays so: the host resolves nothing there.
  CHECK(rewrite_with_root(L"\\\\?\\C:\\Games\\Title", false, L"\\..\\x") == L"\\\\?\\C:\\Games\\Title\\x");
  // Long after the dots are resolved: the long form. Long only before: short.
  const std::wstring name(248 - root.size() - 1, L'a');
  CHECK(rewrite_with_root(root, false, L"\\..\\" + name) == L"\\\\?\\C:\\Games\\Title\\" + name);
  const std::wstring shorter(200, L'a');
  CHECK(rewrite_with_root(root, false, L"\\" + std::wstring(60, L'b') + L"\\..\\" + shorter) ==
        L"C:\\Games\\Title\\" + shorter);
  // Without a `.` or `..` component nothing changes (hle1_files_rewrite_with_root has the rest).
  CHECK(rewrite_with_root(root, false, L"\\data//sub\\file.bin") == L"C:\\Games\\Title\\data//sub\\file.bin");
  CHECK(rewrite_with_root(root, false, L"") == L"C:\\Games\\Title\\");
}

TEST(hle_files_an_overflowing_fread_request_has_no_total) {
  using hle::files::detail::fread_total;
  constexpr usize kMax = std::numeric_limits<usize>::max();
  CHECK(fread_total(4, 1024) == std::optional<usize>(4096));
  CHECK(fread_total(0, kMax) == std::optional<usize>(0));
  CHECK(fread_total(kMax, 0) == std::optional<usize>(0));
  CHECK(!fread_total(kMax, 2).has_value());
  CHECK(!fread_total(kMax / 2 + 1, 2).has_value());
}

// Third batch of the runtime: xsystem, xgame, lifecycle, storage, display,
// xgamesave, xstore. Everything written goes under the current directory
// and is removed again.
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <windows.h>

#include "check.h"
#include "larp/core/base.h"
#include "larp/gpu/console.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/display.h"
#include "larp/hle/modules/lifecycle.h"
#include "larp/hle/modules/storage.h"
#include "larp/hle/modules/xgame.h"
#include "larp/hle/modules/xgameruntime.h"
#include "larp/hle/modules/xgamesave.h"
#include "larp/hle/modules/xpackage.h"
#include "larp/hle/modules/xstore.h"
#include "larp/hle/modules/xsystem.h"
#include "larp/hle/runtime.h"

namespace {

using namespace larp;
namespace fs = std::filesystem;
namespace rt = larp::hle::xgameruntime;
namespace xsystem = larp::hle::xsystem;
namespace xgame = larp::hle::xgame;
namespace lifecycle = larp::hle::lifecycle;
namespace storage = larp::hle::storage;
namespace display = larp::hle::display;
namespace gs = larp::hle::xgamesave;
namespace xstore = larp::hle::xstore;
namespace runtime = larp::hle::runtime;
namespace console = larp::gpu::console;

using rt::Hresult;
using rt::Object;

// A method of an object, as title code calls it: by slot.
template <class Fn>
Fn* slot(const Object& object, usize index) {
  return reinterpret_cast<Fn*>(reinterpret_cast<uptr>(object.vtable[index]));
}

// A folder under the current directory, removed at the end; the title is
// reset too.
struct Scratch {
  fs::path dir;
  explicit Scratch(const char* name) {
    std::error_code ec;
    dir = check::work_dir() / name;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
  }
  ~Scratch() {
    std::error_code ec;
    fs::remove_all(dir, ec);
    runtime::set_title(runtime::Title{});
  }
  Scratch(const Scratch&) = delete;
  Scratch& operator=(const Scratch&) = delete;
};

std::string_view text_of(const u8* bytes) { return reinterpret_cast<const char*>(bytes); }

void* local_machine() { return reinterpret_cast<void*>(uptr{0xffff'ffff'8000'0002ull}); }

u32 read_console_mode(void* key, u32* kind) {
  u32 value = 0;
  u32 size = sizeof value;
  const u32 status = xsystem::RegQueryValueExW(key, L"consolemode", nullptr, kind, reinterpret_cast<u8*>(&value), &size);
  return status == 0 && size == 4 ? value : 0xffff'ffffu;
}

}  // namespace

TEST(xsystem_device_type_and_names_for_both_consoles) {
  CHECK(xsystem::console_mode(console::Console::SeriesX) == 0x64);
  CHECK(xsystem::console_mode(console::Console::SeriesS) == 0x60);

  void* key = nullptr;
  CHECK(xsystem::RegOpenKeyW(local_machine(), L"software\\microsoft\\windows nt\\currentversion\\oem", &key) == 0);
  REQUIRE(key != nullptr);
  void* ex_key = nullptr;
  CHECK(xsystem::RegOpenKeyExW(local_machine(), L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM", 0, 0x20019,
                               &ex_key) == 0);
  CHECK(ex_key == key);
  // The key has no subkeys and one value.
  void* sub = nullptr;
  CHECK(xsystem::RegOpenKeyW(key, L"anything", &sub) == 2);
  u32 size = 4;
  u8 data[4] = {};
  CHECK(xsystem::RegQueryValueExW(key, L"Other", nullptr, nullptr, data, &size) == 2);
  CHECK(xsystem::RegQueryValueExW(key, L"ConsoleMode", nullptr, nullptr, data, nullptr) == 87);
  size = 2;
  CHECK(xsystem::RegQueryValueExW(key, L"ConsoleMode", nullptr, nullptr, data, &size) == 234);
  CHECK(size == 4);
  u32 kind = 0;
  size = 0;
  CHECK(xsystem::RegQueryValueExW(key, L"ConsoleMode", nullptr, &kind, nullptr, &size) == 0);
  CHECK(kind == 4);
  CHECK(size == 4);

  using Analytics = xsystem::AnalyticsInfo*(const Object*, xsystem::AnalyticsInfo*);
  const auto analytics = slot<Analytics>(xsystem::analytics_object, 3);

  console::set(console::Console::SeriesS);
  kind = 0;
  CHECK(read_console_mode(key, &kind) == 0x60);
  CHECK(kind == 4);
  xsystem::AnalyticsInfo info;
  std::memset(&info, 0xff, sizeof info);
  CHECK(analytics(&xsystem::analytics_object, &info) == &info);
  CHECK(text_of(info.family) == "Xbox");
  CHECK(text_of(info.form) == "Xbox Series S");
  CHECK(info.os == (xsystem::Version{10, 0, 22000, 0}));
  CHECK(info.hosting_os == info.os);

  console::set(console::Console::SeriesX);
  CHECK(read_console_mode(key, nullptr) == 0x64);
  std::memset(&info, 0xff, sizeof info);
  analytics(&xsystem::analytics_object, &info);
  CHECK(text_of(info.form) == "Xbox Series X");

  CHECK(xsystem::RegCloseKey(key) == 0);

  using Getter = Hresult(const Object*, usize, u8*, usize*);
  u8 buffer[64] = {};
  usize used = 0;
  CHECK(slot<Getter>(xsystem::object, 4)(&xsystem::object, sizeof buffer, buffer, &used) == rt::kOk);
  CHECK(text_of(buffer) == "RETAIL");
  CHECK(slot<Getter>(xsystem::object, 3)(&xsystem::object, sizeof buffer, buffer, &used) == rt::kOk);
  CHECK(text_of(buffer).size() == 38);
  CHECK(slot<Getter>(xsystem::object, 5)(&xsystem::object, sizeof buffer, buffer, &used) == rt::kOk);
  CHECK(text_of(buffer).size() == 44);

  const hle::HleModule module = xsystem::module();
  CHECK(module.name == "device type");
  CHECK(module.exports.size() == 4);
  CHECK(module.serves("advapi32.dll"));
}

TEST(xgame_title_features_and_relaunch_arguments) {
  runtime::Title title;
  title.id = 0x1234abcd;
  runtime::set_title(title);
  u32 id = 0;
  CHECK(slot<Hresult(const Object*, u32*)>(xgame::title_object, 3)(&xgame::title_object, &id) == rt::kOk);
  CHECK(id == 0x1234abcd);
  runtime::set_title(runtime::Title{});

  const auto available = slot<bool(const Object*, u32)>(xgame::features_object, 3);
  CHECK(available(&xgame::features_object, 0));
  CHECK(available(&xgame::features_object, 16));
  CHECK(!available(&xgame::features_object, 17));
  CHECK(available(&xgame::features_object, 20));
  CHECK(!available(&xgame::features_object, 21));

  u64 token = 0;
  using Register = Hresult(const Object*, const void*, void*, const void*, u64*);
  CHECK(slot<Register>(xgame::invites_object, 3)(&xgame::invites_object, nullptr, nullptr, nullptr, &token) == rt::kOk);
  CHECK(slot<bool(const Object*, u64, bool)>(xgame::invites_object, 4)(&xgame::invites_object, token, true));

  using Args = std::vector<std::wstring>;
  const Args ours = {L"run", L"--console", L"s", L"C:\\game\\a.exe", L"--", L"-old"};
  CHECK(xgame::detail::relaunch_args(ours, L"C:\\game\\a.exe", "G:\\b.exe", "  -x  -y\t") ==
        (Args{L"run", L"--console", L"s", L"G:\\b.exe", L"--", L"-x", L"-y"}));
  CHECK(xgame::detail::relaunch_args(ours, L"C:\\game\\a.exe", "", "   ") ==
        (Args{L"run", L"--console", L"s", L"C:\\game\\a.exe"}));
}

TEST(lifecycle_window_fit_and_module) {
  const lifecycle::detail::Area area{0, 0, 1920, 1080};
  CHECK(lifecycle::detail::fit_into(area, 1280, 720) == (std::pair<i32, i32>{1280, 720}));
  CHECK(lifecycle::detail::fit_into(area, 3840, 2160) == (std::pair<i32, i32>{1920, 1080}));
  const i32 use_default = static_cast<i32>(0x80000000u);  // CW_USEDEFAULT
  CHECK(lifecycle::detail::fit_into(area, use_default, use_default) == (std::pair<i32, i32>{use_default, use_default}));
  const auto tall = lifecycle::detail::fit_into(area, 1000, 4320);
  CHECK(tall.second == 1080);
  CHECK(tall.first == 250);

  usize registration = 0;
  CHECK(lifecycle::RegisterAppStateChangeNotification(nullptr, nullptr, &registration) == 87);
  const hle::HleModule module = lifecycle::module();
  CHECK(module.name == "lifecycle");
  CHECK(module.exports.size() == 6);
}

TEST(storage_path_and_space) {
  using PathSize = Hresult(const Object*, usize*);
  using PathText = Hresult(const Object*, usize, u8*, usize*);
  const auto path_size = slot<PathSize>(storage::object, 3);
  const auto path_text = slot<PathText>(storage::object, 4);

  // Before the title is set there is no storage.
  runtime::set_title(runtime::Title{});
  usize size = 0;
  CHECK(path_size(&storage::object, &size) == rt::kNotSupported);
  CHECK(!storage::detail::folder().has_value());

  Scratch scratch("larp_hle3_storage");
  runtime::Title title;
  title.id = 0x0badf00d;
  title.storage = scratch.dir / "storage";
  title.storage_bytes = u64{1} << 20;
  std::error_code ec;
  fs::create_directories(title.storage / "sub", ec);
  runtime::set_title(title);

  const auto folder = storage::detail::folder();
  REQUIRE(folder.has_value());
  REQUIRE(folder->size() == 3);
  CHECK((*folder)[0] >= 'D' && (*folder)[0] <= 'Z');
  CHECK(folder->substr(1) == ":\\");
  // The same folder keeps its letter.
  CHECK(storage::detail::folder() == folder);

  CHECK(path_size(&storage::object, &size) == rt::kOk);
  CHECK(size == 4);
  u8 buffer[16] = {};
  usize used = 0;
  CHECK(path_text(&storage::object, 3, buffer, &used) == storage::kFail);
  CHECK(path_text(&storage::object, sizeof buffer, buffer, &used) == rt::kOk);
  CHECK(text_of(buffer) == *folder);

  {
    std::ofstream file(title.storage / "sub" / "data.bin", std::ios::binary);
    file << "0123456789";
  }
  storage::SpaceInfo info{};
  CHECK(slot<Hresult(const Object*, storage::SpaceInfo*)>(storage::object, 5)(&storage::object, &info) == rt::kOk);
  CHECK(info.used == 10);
  CHECK(info.total == (u64{1} << 20));
  CHECK(info.total_free == (u64{1} << 20) - 10);
  CHECK(info.available_free <= info.total_free);
  CHECK(storage::disk_free(title.storage) > 0);
}

namespace {

struct Seen {
  int count = 0;
  std::string name;
  std::string display;
  u32 blob_count = 0;
  u64 total_size = 0;
  bool needs_sync = true;
};

bool see_container(const gs::ContainerInfo* info, void* context) {
  Seen& seen = *static_cast<Seen*>(context);
  ++seen.count;
  seen.name = info->name;
  seen.display = info->display_name;
  seen.blob_count = info->blob_count;
  seen.total_size = info->total_size;
  seen.needs_sync = info->needs_sync;
  return true;
}

bool see_blob(const gs::BlobInfo* info, void* context) {
  auto& names = *static_cast<std::vector<std::pair<std::string, u32>>*>(context);
  names.emplace_back(info->name, info->size);
  return true;
}

// A blob as the title reads it.
struct TitleBlob {
  const char* name;
  u32 size;
  const u8* data;
};
static_assert(sizeof(TitleBlob) == 24);

TitleBlob blob_at(const u8* buffer, usize index) {
  TitleBlob out{};
  std::memcpy(&out, buffer + index * sizeof(TitleBlob), sizeof out);
  return out;
}

}  // namespace

TEST(xgamesave_names_and_formats) {
  using namespace gs::detail;
  CHECK(file_name("Save_1-a") == "Save_1-a");
  CHECK(file_name("a b.c/d") == "a%20b%2Ec%2Fd");
  CHECK(decode("a%20b%2Ec%2Fd") == std::optional<std::string>("a b.c/d"));
  CHECK(!decode("a.b").has_value());
  CHECK(!decode("a%2").has_value());
  CHECK(!decode("a%ZZ").has_value());
  CHECK(!decode("%FF").has_value());  // not UTF-8

  CHECK(valid_container("worlds/Slot_1"));
  CHECK(valid_container("a.b-c"));
  CHECK(!valid_container(""));
  CHECK(!valid_container("a/"));
  CHECK(!valid_container("a."));
  CHECK(!valid_container("a..b"));
  CHECK(!valid_container("a b"));
  CHECK(!valid_container("a.b/c"));
  CHECK(valid_container(std::string(256, 'a')));
  CHECK(!valid_container(std::string(257, 'a')));

  const fs::path root = "root";
  CHECK(container_dir(root, "a") != container_dir(root, "A"));
  CHECK(container_dir(root, "a").filename() == fs::path("a~af63dc4c8601ec8c"));
  const std::string long_name(200, 'x');
  CHECK(container_dir(root, long_name).filename().string().size() == 100 + 1 + 16);

  const std::string_view blobs[] = {"one", "two"};
  const std::vector<u8> bytes = manifest("name", "", blobs);
  CHECK(bytes.size() == 4 + 4 + 4 + 4 + 3 + 4 + 3);
  CHECK(bytes[0] == 4 && bytes[1] == 0);
  const auto parsed = parse_manifest(bytes);
  REQUIRE(parsed.has_value());
  CHECK(*parsed == (std::vector<std::string>{"name", "", "one", "two"}));
  CHECK(!parse_manifest(std::span<const u8>(bytes).first(bytes.size() - 1)).has_value());
  CHECK(!parse_manifest(std::span<const u8>(bytes).first(8)).has_value());  // one string only

  const u64 quota = u64{256} << 20;
  const u64 plenty = ~u64{0};
  CHECK(!no_room(10, 0, 0, 100).has_value());
  CHECK(no_room(quota + 1, 0, 0, plenty) == std::optional<Hresult>(gs::kQuotaExceeded));
  CHECK(no_room(10, 0, 0, 5) == std::optional<Hresult>(gs::kOutOfLocalStorage));
  CHECK(!no_room(100, 100, quota, plenty).has_value());
  CHECK(no_room(101, 100, quota, plenty) == std::optional<Hresult>(gs::kQuotaExceeded));

  const std::vector<Blob> one = {{"a", {1, 2}}};
  const std::vector<u8> laid = layout(one, 0x1000);
  REQUIRE(laid.size() == 24 + 2 + 2);
  u64 name_at = 0, data_at = 0;
  u32 size = 0;
  std::memcpy(&name_at, laid.data(), 8);
  std::memcpy(&size, laid.data() + 8, 4);
  std::memcpy(&data_at, laid.data() + 16, 8);
  CHECK(name_at == 0x1000 + 24);
  CHECK(size == 2);
  CHECK(data_at == 0x1000 + 26);
  CHECK(laid[24] == 'a' && laid[25] == 0 && laid[26] == 1 && laid[27] == 2);
}

TEST(xgamesave_round_trip_on_disk) {
  using gs::detail::Container;
  using gs::detail::Provider;
  using gs::detail::Update;
  using CreateContainer = Hresult(const Object*, const Provider*, const char*, Container**);
  using CloseContainer = void(const Object*, Container*);
  using CreateUpdate = Hresult(const Object*, const Container*, const char*, Update**);
  using CloseUpdate = void(const Object*, Update*);
  using WriteBlob = Hresult(const Object*, Update*, const char*, const u8*, usize);
  using DeleteBlob = Hresult(const Object*, Update*, const char*);
  using ReadBlobs = Hresult(const Object*, const Container*, const char* const*, u32*, usize, u8*);
  using Enumerate = Hresult(const Object*, const Provider*, void*, gs::ContainerCallback*);
  using Info = Hresult(const Object*, const Provider*, const char*, void*, gs::ContainerCallback*);
  using EnumerateBlobs = Hresult(const Object*, const Container*, const char*, void*, gs::BlobCallback*);
  const Object* self = &gs::object;
  const auto create_container = slot<CreateContainer>(gs::object, 16);
  const auto close_container = slot<CloseContainer>(gs::object, 17);
  const auto create_update = slot<CreateUpdate>(gs::object, 23);
  const auto close_update = slot<CloseUpdate>(gs::object, 24);
  const auto write_blob = slot<WriteBlob>(gs::object, 25);
  const auto delete_blob = slot<DeleteBlob>(gs::object, 26);
  const auto read_blobs = slot<ReadBlobs>(gs::object, 20);
  const auto enumerate = slot<Enumerate>(gs::object, 14);
  const auto container_info = slot<Info>(gs::object, 13);
  const auto enumerate_blobs = slot<EnumerateBlobs>(gs::object, 19);

  Scratch scratch("larp_hle3_saves");
  const auto provider = gs::detail::open_provider(scratch.dir / "saves", "cfg/1");
  REQUIRE(provider.has_value());
  CHECK(provider->root.filename() == fs::path("cfg%2F1"));
  CHECK(provider->root.parent_path().parent_path() == scratch.dir / "saves");
  CHECK(fs::is_directory(provider->root));
  // No configuration and an empty one are the same folder.
  const auto unnamed = gs::detail::open_provider(scratch.dir / "saves", "");
  REQUIRE(unnamed.has_value());
  CHECK(unnamed->root.filename() == fs::path("default"));
  CHECK(provider->remaining() == (u64{256} << 20));

  const char* name = "worlds/Slot_1";
  Container* container = nullptr;
  CHECK(create_container(self, &*provider, "bad name!", &container) == gs::kInvalidContainerName);
  REQUIRE(create_container(self, &*provider, name, &container) == rt::kOk);
  REQUIRE(container != nullptr);
  const fs::path dir = gs::detail::container_dir(provider->root, name);
  CHECK(container->dir == dir);
  // The container exists once an update to it is submitted.
  CHECK(!fs::exists(dir));
  alignas(8) u8 buffer[512] = {};
  u32 count = 0;
  CHECK(read_blobs(self, container, nullptr, &count, sizeof buffer, buffer) == gs::kBlobNotFound);

  // First version: two blobs.
  Update* update = nullptr;
  REQUIRE(create_update(self, container, "First world", &update) == rt::kOk);
  REQUIRE(update != nullptr);
  const u8 level[] = {1, 2, 3, 4, 5};
  CHECK(write_blob(self, update, "level", level, sizeof level) == rt::kOk);
  CHECK(write_blob(self, update, "Player.dat", reinterpret_cast<const u8*>("hello"), 5) == rt::kOk);
  CHECK(write_blob(self, update, "", level, 1) == static_cast<Hresult>(0x80070057u));
  CHECK(write_blob(self, update, "big", level, (usize{16} << 20) + 1) == gs::kUpdateTooBig);
  CHECK(update->submit() == rt::kOk);
  close_update(self, update);

  CHECK(fs::is_regular_file(dir / "v1" / "manifest"));
  CHECK(fs::is_regular_file(dir / "v1" / "0"));
  CHECK(fs::is_regular_file(dir / "v1" / "1"));
  CHECK(!fs::exists(dir / "v1.new"));
  CHECK(fs::file_size(dir / "v1" / "0") == 5);

  // Read back, all blobs, in name order (bytewise).
  count = 0;
  CHECK(read_blobs(self, container, nullptr, &count, 8, buffer) == gs::kBufferTooSmall);
  REQUIRE(read_blobs(self, container, nullptr, &count, sizeof buffer, buffer) == rt::kOk);
  REQUIRE(count == 2);
  TitleBlob first = blob_at(buffer, 0);
  TitleBlob second = blob_at(buffer, 1);
  CHECK(std::string_view(first.name) == "Player.dat");
  CHECK(first.size == 5);
  CHECK(std::memcmp(first.data, "hello", 5) == 0);
  CHECK(std::string_view(second.name) == "level");
  CHECK(second.size == 5);
  CHECK(std::memcmp(second.data, level, 5) == 0);
  CHECK(provider->remaining() == (u64{256} << 20) - 10);

  // Second version: one blob deleted, one added, one kept; the display name
  // stays.
  update = nullptr;
  REQUIRE(create_update(self, container, nullptr, &update) == rt::kOk);
  CHECK(delete_blob(self, update, "level") == rt::kOk);
  CHECK(write_blob(self, update, "extra", nullptr, 0) == rt::kOk);
  CHECK(update->submit() == rt::kOk);
  close_update(self, update);
  CHECK(fs::is_regular_file(dir / "v2" / "manifest"));
  CHECK(!fs::exists(dir / "v1"));

  const char* wanted[] = {"Player.dat"};
  count = 1;
  REQUIRE(read_blobs(self, container, wanted, &count, sizeof buffer, buffer) == rt::kOk);
  CHECK(count == 1);
  first = blob_at(buffer, 0);
  CHECK(std::string_view(first.name) == "Player.dat");
  CHECK(std::memcmp(first.data, "hello", 5) == 0);
  const char* gone[] = {"level"};
  count = 1;
  CHECK(read_blobs(self, container, gone, &count, sizeof buffer, buffer) == gs::kBlobNotFound);

  std::vector<std::pair<std::string, u32>> blobs;
  CHECK(enumerate_blobs(self, container, nullptr, &blobs, &see_blob) == rt::kOk);
  CHECK(blobs == (std::vector<std::pair<std::string, u32>>{{"Player.dat", 5}, {"extra", 0}}));
  blobs.clear();
  CHECK(enumerate_blobs(self, container, "ex", &blobs, &see_blob) == rt::kOk);
  CHECK(blobs.size() == 1);

  Seen seen;
  CHECK(enumerate(self, &*provider, &seen, &see_container) == rt::kOk);
  CHECK(seen.count == 1);
  CHECK(seen.name == name);
  CHECK(seen.display == "First world");
  CHECK(seen.blob_count == 2);
  CHECK(seen.total_size == 5);
  CHECK(!seen.needs_sync);
  seen = Seen{};
  CHECK(container_info(self, &*provider, "worlds/slot_1", &seen, &see_container) == rt::kOk);
  CHECK(seen.count == 0);  // names are exact
  CHECK(container_info(self, &*provider, name, &seen, &see_container) == rt::kOk);
  CHECK(seen.count == 1);

  // The store itself reads the same.
  const auto all = gs::detail::read(*container, std::nullopt);
  REQUIRE(all.has_value());
  REQUIRE(all->size() == 2);
  CHECK((*all)[0].first == "Player.dat");
  CHECK((*all)[1].second.empty());

  // Deleting removes the folder; deleting again is no error.
  CHECK(gs::detail::delete_container(provider->root, name) == rt::kOk);
  CHECK(!fs::exists(dir));
  CHECK(gs::detail::delete_container(provider->root, name) == rt::kOk);
  seen = Seen{};
  CHECK(enumerate(self, &*provider, &seen, &see_container) == rt::kOk);
  CHECK(seen.count == 0);
  CHECK(provider->remaining() == (u64{256} << 20));
  close_container(self, container);
}

TEST(xstore_license_and_ownership_defaults) {
  Scratch scratch("larp_hle3_store");
  runtime::Title title;
  title.id = 0x2468ace0;
  title.store_id = "9NTESTSTORE1";
  runtime::set_title(title);

  xstore::GameLicense license = xstore::detail::game_license();
  CHECK(text_of(license.sku_store_id) == "9NTESTSTORE1/0010");
  CHECK(license.is_active);
  CHECK(!license.is_trial);
  CHECK(!license.is_trial_owned_by_this_user);
  CHECK(!license.is_disc_license);
  CHECK(license.trial_seconds_remaining == 0);
  CHECK(license.trial_unique_id[0] == 0);
  CHECK(license.expiration == 0);

  const Object* self = &xstore::object;
  const auto valid = slot<bool(const Object*, const void*)>(xstore::object, 22);
  CHECK(valid(self, xstore::detail::valid_license()));
  CHECK(!valid(self, xstore::detail::invalid_license()));
  CHECK(!valid(self, nullptr));
  CHECK(xstore::detail::valid_license() != xstore::detail::invalid_license());

  const void* context = nullptr;
  CHECK(slot<Hresult(const Object*, const void*, const void**)>(xstore::object, 3)(self, nullptr, &context) == rt::kOk);
  CHECK(context != nullptr);
  // The user owns no add-ons: queries are empty and have one page.
  CHECK(!slot<bool(const Object*, const void*)>(xstore::object, 16)(self, context));
  CHECK(slot<Hresult(const Object*, const void*, void*, const void*)>(xstore::object, 15)(self, context, nullptr,
                                                                                         nullptr) == rt::kOk);

  // The game's own store id maps to its installation; nothing else does.
  using PackageId = Hresult(const Object*, const char*, usize, u8*);
  const auto package_identifier = slot<PackageId>(xstore::object, 65);
  u8 buffer[64] = {};
  CHECK(package_identifier(self, "9NTESTSTORE1", sizeof buffer, buffer) == rt::kOk);
  CHECK(text_of(buffer) == hle::xpackage::identifier());
  CHECK(package_identifier(self, "9NOTHERSTORE", sizeof buffer, buffer) == hle::xpackage::kNoPackage);
  CHECK(package_identifier(self, nullptr, sizeof buffer, buffer) == hle::xpackage::kNoPackage);

  // A store id too long for the SKU field is cut, NUL kept.
  title.store_id = "0123456789ABCDEFGHIJ";
  runtime::set_title(title);
  license = xstore::detail::game_license();
  CHECK(text_of(license.sku_store_id) == "0123456789ABCDEFG");

  // Without a store id in the manifest nothing maps.
  runtime::set_title(runtime::Title{});
  CHECK(package_identifier(self, "", sizeof buffer, buffer) == hle::xpackage::kNoPackage);
  static_assert(xstore::kNetworkError == static_cast<Hresult>(0x89245301u));
}

TEST(query_api_impl_returns_the_ported_areas) {
  CHECK(xsystem::interfaces().size() == 3);
  CHECK(xgame::interfaces().size() == 4);
  CHECK(storage::interfaces().size() == 2);
  CHECK(display::interfaces().size() == 3);
  CHECK(gs::interfaces().size() == 2);
  CHECK(xstore::interfaces().size() == 2);

  for (const auto list : {xsystem::interfaces(), xgame::interfaces(), storage::interfaces(), display::interfaces(),
                          gs::interfaces(), xstore::interfaces()}) {
    for (const rt::Interface& wanted : list) {
      void* out = nullptr;
      CHECK(rt::QueryApiImpl(&wanted.provider, &wanted.iid, &out) == rt::kOk);
      CHECK(out == wanted.object);
    }
  }

  void* out = nullptr;
  CHECK(rt::QueryApiImpl(&xsystem::kProvider, &xsystem::kIid, &out) == rt::kOk);
  CHECK(out == &xsystem::object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&xsystem::kAnalytics, &xsystem::kAnalytics, &out) == rt::kOk);
  CHECK(out == &xsystem::analytics_object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&xgame::kFeatures, &xgame::kFeatures, &out) == rt::kOk);
  CHECK(out == &xgame::features_object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&storage::kProvider, &storage::kIid2026, &out) == rt::kOk);
  CHECK(out == &storage::object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&display::kShell, &display::kShell, &out) == rt::kOk);
  CHECK(out == &display::shell_object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&gs::kProvider, &gs::kIid2026, &out) == rt::kOk);
  CHECK(out == &gs::object);
  out = nullptr;
  CHECK(rt::QueryApiImpl(&xstore::kProvider, &xstore::kDurablesIid, &out) == rt::kOk);
  CHECK(out == &xstore::object);

  // An interface id of another area's provider is still refused.
  out = nullptr;
  CHECK(rt::QueryApiImpl(&xstore::kProvider, &xsystem::kIid, &out) != rt::kOk);
}

// ---- release 06c7b857 ----

namespace {

void put_file(const fs::path& path, std::string_view bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_text(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A committed version made by hand: the manifest and the blobs `0`, `1`, ...
void put_version(const fs::path& dir, u64 number, std::string_view name,
                 std::initializer_list<std::pair<std::string_view, std::string_view>> blobs) {
  const fs::path version = dir / ("v" + std::to_string(number));
  std::error_code ec;
  fs::create_directories(version, ec);
  std::vector<std::string_view> names;
  usize i = 0;
  for (const auto& [blob, data] : blobs) {
    names.push_back(blob);
    put_file(version / std::to_string(i++), data);
  }
  const std::vector<u8> manifest = gs::detail::manifest(name, "", names);
  put_file(version / "manifest", std::string_view(reinterpret_cast<const char*>(manifest.data()), manifest.size()));
}

std::string text_of(const std::vector<u8>& bytes) { return std::string(bytes.begin(), bytes.end()); }

}  // namespace

// xgamesave.rs `a_bad_newer_version_does_not_displace_the_last_complete_save`.
TEST(xgamesave_bad_newer_version_does_not_displace_the_last_complete_save) {
  Scratch scratch("larp_hle3_recover");
  const fs::path dir = gs::detail::container_dir(scratch.dir, "test");
  put_version(dir, 1, "test", {{"checkpoint", "last good"}});
  // A torn manifest, a version with a blob missing, another container's
  // version, and a name that is no version's.
  fs::create_directories(dir / "v2");
  put_file(dir / "v2" / "manifest", "torn");
  put_version(dir, 3, "test", {});
  {
    const std::string_view missing[] = {"missing"};
    const std::vector<u8> manifest = gs::detail::manifest("test", "", missing);
    put_file(dir / "v3" / "manifest", std::string_view(reinterpret_cast<const char*>(manifest.data()), manifest.size()));
  }
  put_version(dir, 4, "another slot", {{"checkpoint", "wrong slot"}});
  fs::create_directories(dir / "v09");
  fs::create_directories(dir / "v7.new");

  const gs::detail::Container container{"test", dir};
  auto blobs = gs::detail::read(container, std::nullopt);
  REQUIRE(blobs.has_value() && blobs->size() == 1);
  CHECK(text_of((*blobs)[0].second) == "last good");
  // What a crash left of an unfinished version is gone; nothing else is.
  CHECK(!fs::exists(dir / "v7.new") && fs::exists(dir / "v2") && fs::exists(dir / "v4"));

  gs::detail::Update update;
  update.name = "test";
  update.dir = dir;
  update.changes.push_back({"checkpoint", std::vector<u8>{'n', 'e', 'x', 't'}});
  CHECK(update.submit() == rt::kOk);
  // The next number is past every occupied one.
  CHECK(fs::is_regular_file(dir / "v5" / "manifest"));
  blobs = gs::detail::read(container, std::nullopt);
  REQUIRE(blobs.has_value() && blobs->size() == 1);
  CHECK(text_of((*blobs)[0].second) == "next");
  // Older ones are pruned once a complete version is found; `v09` is no version.
  CHECK(!fs::exists(dir / "v4") && !fs::exists(dir / "v2") && !fs::exists(dir / "v1"));
  CHECK(fs::is_directory(dir / "v09"));
}

TEST(xgamesave_no_complete_version_is_an_error_not_an_empty_container) {
  Scratch scratch("larp_hle3_broken");
  const fs::path dir = gs::detail::container_dir(scratch.dir, "test");
  fs::create_directories(dir / "v2");
  put_file(dir / "v2" / "manifest", "torn");
  const gs::detail::Container container{"test", dir};
  const auto blobs = gs::detail::read(container, std::nullopt);
  CHECK(!blobs.has_value() && blobs.error() == gs::kNoAccess);
  // An update does not write over it either.
  gs::detail::Update update;
  update.name = "test";
  update.dir = dir;
  update.changes.push_back({"a", std::vector<u8>{1}});
  CHECK(update.submit() == gs::kNoAccess);
  CHECK(!fs::exists(dir / "v1") && !fs::exists(dir / "v3"));
}

// xgamesave.rs `a_blob_that_cannot_be_read_is_not_lost_when_the_old_layout_is_moved`.
TEST(xgamesave_unreadable_blob_is_not_lost_when_the_old_layout_is_moved) {
  Scratch scratch("larp_hle3_migrate");
  auto provider = gs::detail::open_provider(scratch.dir, std::nullopt);
  REQUIRE(provider.has_value());
  const fs::path root = provider->root;
  const fs::path old = root / gs::detail::file_name("slot");
  fs::create_directories(old);
  put_file(old / gs::detail::file_name("a"), "first");
  put_file(old / gs::detail::file_name("b"), "second");
  put_file(old / ".display", "Slot");
  {
    // Open with no sharing, as a scanner or a backup tool may hold it.
    const HANDLE held = ::CreateFileW((old / gs::detail::file_name("b")).c_str(), GENERIC_READ, 0, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    (void)gs::detail::open_provider(scratch.dir, std::nullopt);  // the move is tried, and refused
    ::CloseHandle(held);
    CHECK(fs::is_regular_file(old / gs::detail::file_name("b")));
    CHECK(!fs::exists(gs::detail::container_dir(root, "slot") / "v1"));
  }
  (void)gs::detail::open_provider(scratch.dir, std::nullopt);  // now whole
  const gs::detail::Container container{"slot", gs::detail::container_dir(root, "slot")};
  const auto blobs = gs::detail::read(container, std::nullopt);
  REQUIRE(blobs.has_value() && blobs->size() == 2);
  CHECK((*blobs)[0].first == "a" && (*blobs)[1].first == "b" && text_of((*blobs)[1].second) == "second");
  CHECK(!fs::exists(old));
}

// xgamesave.rs `crash_after_migration_commit_does_not_duplicate_container`.
TEST(xgamesave_crash_after_migration_commit_does_not_duplicate_container) {
  Scratch scratch("larp_hle3_dedup");
  auto provider = gs::detail::open_provider(scratch.dir, std::nullopt);
  REQUIRE(provider.has_value());
  const fs::path root = provider->root;
  const fs::path old = root / gs::detail::file_name("slot");
  const fs::path dir = gs::detail::container_dir(root, "slot");
  put_version(dir, 1, "slot", {{"a", "data"}});
  // The state after the commit and before the old folder went; twice, as
  // the first count's scan removes the old folder.
  const u64 quota = u64{256} << 20;
  for (int round = 0; round < 2; ++round) {
    fs::create_directories(old);
    put_file(old / gs::detail::file_name("a"), "data");
    CHECK(provider->remaining() == quota - 4);
    CHECK(!fs::exists(old));
  }
}

// lifecycle.rs `suspend_tests`: constrained before quiesced, and a routine
// can cancel a later one.
namespace {
struct SuspendState {
  lifecycle::detail::Notifications suspend;
  usize cancel = 0;
  std::vector<u8> calls;
};
void suspend_prepare(u8 flag, void* context) {
  auto* const s = static_cast<SuspendState*>(context);
  s->calls.push_back(flag);
  s->suspend.remove(s->cancel);
}
void suspend_save(u8 flag, void* context) {
  static_cast<SuspendState*>(context)->calls.push_back(static_cast<u8>(1 + flag));
}
}  // namespace

TEST(lifecycle_constrain_precedes_quiesce_and_can_cancel_a_later_callback) {
  SuspendState s;
  lifecycle::detail::Notifications constrained;
  usize id = 0;
  CHECK(constrained.add(&suspend_prepare, &s, &id) == 0);
  CHECK(s.suspend.add(&suspend_save, &s, &s.cancel) == 0);
  CHECK(s.suspend.add(&suspend_save, &s, &id) == 0);
  CHECK(constrained.add(nullptr, &s, &id) == 87 && constrained.add(&suspend_save, &s, nullptr) == 87);
  lifecycle::detail::constrain_then_suspend(constrained, s.suspend);
  CHECK(s.calls == (std::vector<u8>{1, 2}));
  // A routine that unregisters itself while it runs does not wait for itself.
  s.calls.clear();
  s.cancel = id;
  lifecycle::detail::Notifications self;
  usize own = 0;
  CHECK(self.add(&suspend_prepare, &s, &own) == 0);
  self.notify();
  s.suspend.notify();
  CHECK(s.calls == (std::vector<u8>{1}));

  usize registration = 0;
  CHECK(lifecycle::RegisterAppConstrainedChangeNotification(nullptr, nullptr, &registration) == 87);
  CHECK(lifecycle::RegisterAppConstrainedChangeNotification(&suspend_save, &s, &registration) == 0);
  CHECK(registration != 0);
  lifecycle::UnregisterAppConstrainedChangeNotification(registration);
}

// theme.rs: the title bar's theme.
TEST(lifecycle_title_bar_theme) {
  using lifecycle::detail::theme_mode;
  using lifecycle::detail::ThemeMode;
  using lifecycle::detail::wants_dark;
  CHECK(theme_mode(std::nullopt) == ThemeMode::Auto && theme_mode("auto") == ThemeMode::Auto);
  CHECK(theme_mode(" 1 ") == ThemeMode::Dark && theme_mode("0") == ThemeMode::Off && theme_mode("2") == ThemeMode::Auto);
  CHECK(!wants_dark(ThemeMode::Off, 0).has_value());
  CHECK(wants_dark(ThemeMode::Dark, 1) == true);
  CHECK(wants_dark(ThemeMode::Auto, 0) == true && wants_dark(ThemeMode::Auto, 1) == false);
  CHECK(wants_dark(ThemeMode::Auto, std::nullopt) == false);
}

// lifecycle.rs `wndproc_tests`: a subclassed ANSI window forwards to the
// title's procedure and is forgotten when destroyed, without window
// properties. The window is never shown.
namespace {
std::atomic<int> g_paints{0};
std::atomic<int> g_customs{0};
constexpr UINT kCustomMessage = WM_APP + 0x42;
LRESULT CALLBACK ansi_title_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  if (message == WM_PAINT) {
    ++g_paints;
    PAINTSTRUCT ps{};
    ::BeginPaint(hwnd, &ps);
    ::EndPaint(hwnd, &ps);
    return 0;
  }
  if (message == kCustomMessage) {
    ++g_customs;
    return 0x1234;
  }
  return ::DefWindowProcA(hwnd, message, wparam, lparam);
}
}  // namespace

TEST(lifecycle_subclassed_ansi_window_forwards_and_cleans_up_without_window_props) {
  g_paints = 0;
  g_customs = 0;
  const std::string class_name = "larp_lifecycle_test_" + std::to_string(::GetCurrentProcessId());
  const HINSTANCE instance = ::GetModuleHandleA(nullptr);
  WNDCLASSA wc{};
  wc.lpfnWndProc = &ansi_title_proc;
  wc.hInstance = instance;
  wc.lpszClassName = class_name.c_str();
  REQUIRE(::RegisterClassA(&wc) != 0);
  // Hooked by `CreateWindowExA`; what `GetWindowLongPtrW` gave of an ANSI
  // procedure is the system's call token.
  const HWND hwnd = static_cast<HWND>(lifecycle::CreateWindowExA(0, class_name.c_str(), "larp-test",
                                                                 WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                                                 instance, nullptr));
  REQUIRE(hwnd != nullptr);
  CHECK(::GetPropW(hwnd, L"larp.wndproc") == nullptr);
  CHECK(lifecycle::detail::keeps_title_proc(hwnd));

  ::InvalidateRect(hwnd, nullptr, FALSE);
  ::SendMessageW(hwnd, WM_PAINT, 0, 0);
  CHECK(g_paints == 1);
  RECT rect{};
  CHECK(::GetUpdateRect(hwnd, &rect, FALSE) == 0);
  CHECK(::SendMessageW(hwnd, kCustomMessage, 0, 0) == 0x1234);
  CHECK(g_customs == 1);
  // Hooking the same window again does nothing (no recursion).
  lifecycle::detail::hook_window(hwnd);
  CHECK(::SendMessageW(hwnd, kCustomMessage, 0, 0) == 0x1234);
  CHECK(g_customs == 2);
  CHECK(::DestroyWindow(hwnd) != 0);
  CHECK(!lifecycle::detail::keeps_title_proc(hwnd));
  ::UnregisterClassA(class_name.c_str(), instance);
}

// display.rs: HDR is on only when the GPU layer says the display shows it.
namespace {
bool hdr_on(f32 out[3]) {
  out[0] = 0.01f;
  out[1] = 1000.0f;
  out[2] = 400.0f;
  return true;
}
}  // namespace

TEST(display_hdr_mode_follows_the_layer) {
  using TryEnableHdr = u32(const Object*, u32, void*);
  const hle::GpuHooks before = hle::gpu_hooks();
  hle::GpuHooks hooks = before;
  hooks.hdr_display_info = nullptr;
  hle::set_gpu_hooks(hooks);
  const Object* const object = &display::hdr_object;
  const auto try_enable_hdr = slot<TryEnableHdr>(*object, 4);
  f32 info[3] = {-1.0f, -1.0f, -1.0f};
  CHECK(try_enable_hdr(object, 0, info) == 2 && info[0] == -1.0f);
  hooks.hdr_display_info = &hdr_on;
  hle::set_gpu_hooks(hooks);
  CHECK(try_enable_hdr(object, 0, info) == 1);
  CHECK(info[0] == 0.01f && info[1] == 1000.0f && info[2] == 400.0f);
  CHECK(try_enable_hdr(object, 0, nullptr) == 1);
  hle::set_gpu_hooks(before);
}

// xgamesave.rs `a_newer_version_with_a_torn_manifest_does_not_displace_the_last_complete_save`
// (upstream #5210): cut at a string boundary, a manifest still parses with
// fewer blob names whose files are there; the blob count tells.
TEST(xgamesave_torn_manifest_does_not_displace_the_last_complete_save) {
  Scratch scratch("larp_hle3_torn");
  const auto update_of = [](const fs::path& dir, std::string_view tag) {
    gs::detail::Update update;
    update.name = "slot";
    update.dir = dir;
    for (const char* blob : {"a", "b", "c"}) {
      const std::string data = std::string(tag) + " " + blob;
      update.changes.push_back({blob, std::vector<u8>(data.begin(), data.end())});
    }
    return update;
  };
  std::vector<u8> full;
  {
    const fs::path dir = gs::detail::container_dir(scratch.dir / "whole", "slot");
    REQUIRE(update_of(dir, "old").submit() == rt::kOk);
    const std::string bytes = read_text(dir / "v1" / "manifest");
    full.assign(bytes.begin(), bytes.end());
  }
  REQUIRE(!full.empty());
  std::vector<usize> displaced;
  for (usize cut = 0; cut < full.size(); ++cut) {
    const fs::path dir = gs::detail::container_dir(scratch.dir / std::to_string(cut), "slot");
    if (update_of(dir, "old").submit() != rt::kOk) {
      displaced.push_back(cut);
      continue;
    }
    // A newer version beside it (an update removes the old one only after
    // its commit, so a crash between the two leaves both): whole but for its
    // manifest, cut at `cut`.
    std::error_code ec;
    fs::copy(dir / "v1", dir / "v2", fs::copy_options::recursive, ec);
    REQUIRE(!ec);
    put_file(dir / "v2" / "0", "new a");
    put_file(dir / "v2" / "manifest", std::string_view(reinterpret_cast<const char*>(full.data()), cut));
    const gs::detail::Container container{"slot", dir};
    const auto blobs = gs::detail::read(container, std::nullopt);
    if (!fs::is_directory(dir / "v1") || !blobs || blobs->size() != 3 || text_of((*blobs)[0].second) != "old a") {
      displaced.push_back(cut);
    }
  }
  CHECK(displaced.empty());
}

// xgamesave.rs `the_blob_count_keeps_old_and_empty_saves_readable`.
TEST(xgamesave_blob_count_keeps_old_and_empty_saves_readable) {
  Scratch scratch("larp_hle3_count");
  CHECK(gs::detail::blob_count(1) == (std::vector<u8>{1, 0, 0, 0}));
  // Written before the count (no `blobs` file): read as before.
  const fs::path old = gs::detail::container_dir(scratch.dir, "old");
  put_version(old, 1, "old", {{"a", "kept"}});
  auto blobs = gs::detail::read(gs::detail::Container{"old", old}, std::nullopt);
  REQUIRE(blobs.has_value() && blobs->size() == 1);
  CHECK(text_of((*blobs)[0].second) == "kept");
  // An update writes the count.
  gs::detail::Update update;
  update.name = "old";
  update.dir = old;
  update.changes.push_back({"a", std::vector<u8>{'n', 'e', 'w'}});
  REQUIRE(update.submit() == rt::kOk);
  CHECK(read_text(old / "v2" / "blobs") == std::string("\x01\0\0\0", 4));
  // A count that does not match the manifest, or was cut short: skipped.
  for (const std::string_view count : {std::string_view("\x02\0\0\0", 4), std::string_view("\x01\0", 2),
                                       std::string_view()}) {
    const fs::path dir = gs::detail::container_dir(scratch.dir / std::to_string(count.size()), "bad");
    put_version(dir, 1, "bad", {{"a", "good"}});
    put_version(dir, 2, "bad", {{"a", "newer"}});
    put_file(dir / "v2" / "blobs", count);
    blobs = gs::detail::read(gs::detail::Container{"bad", dir}, std::nullopt);
    REQUIRE(blobs.has_value() && blobs->size() == 1);
    CHECK(text_of((*blobs)[0].second) == "good");
    CHECK(fs::is_directory(dir / "v1"));
  }
}

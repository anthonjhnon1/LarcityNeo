// The system check's questions to Windows and its run (syscheck.h). Every probe is a few calls with no
// device made and no network; one that fails leaves its field unknown.
#include <windows.h>

#include <dxgi1_6.h>
#include <winioctl.h>

#include <bit>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <memory>
#include <new>
#include <system_error>

#include "larp/core/log.h"
#include "larp/hle/settings.h"
#include "start.h"
#include "syscheck.h"

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

extern "C" __declspec(dllimport) LONG __stdcall RtlGetVersion(OSVERSIONINFOW* info);
#pragma comment(lib, "ntdll.lib")

namespace larp::app::syscheck {

namespace {

std::string utf8(std::wstring_view w) {
  if (w.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<usize>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::string trimmed(std::string v) {
  while (!v.empty() && (v.back() == ' ' || v.back() == '\0')) v.pop_back();
  usize from = 0;
  while (from < v.size() && v[from] == ' ') ++from;
  return v.substr(from);
}

std::optional<u32> reg_dword(HKEY root, const wchar_t* key, const wchar_t* value) {
  DWORD data = 0;
  DWORD size = sizeof data;
  if (RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &data, &size) != ERROR_SUCCESS) return std::nullopt;
  return static_cast<u32>(data);
}

// A text value, or the first text of a list of them.
std::wstring reg_text(HKEY root, const wchar_t* key, const wchar_t* value) {
  wchar_t data[512] = {};
  DWORD size = sizeof data - sizeof(wchar_t);
  if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_RT_REG_MULTI_SZ, nullptr, data, &size) != ERROR_SUCCESS)
    return {};
  return std::wstring(data, wcsnlen(data, std::size(data)));
}

// The card's PCI vendor from the WDDM kernel (gdi32's D3DKMTQueryAdapterInfo, physical adapter device ids),
// which a DXGI wrapper does not see; none when the kernel cannot be asked. The same query as the AMD
// line's patches/rust/amd/0001.
std::optional<u32> kernel_vendor(LUID luid) {
  if (luid.LowPart == 0 && luid.HighPart == 0) return std::nullopt;
  struct OpenAdapterFromLuid {
    LUID luid;
    u32 adapter;
  };
  struct CloseAdapter {
    u32 adapter;
  };
  struct QueryAdapterInfo {
    u32 adapter;
    u32 kind;
    void* data;
    u32 size;
  };
  struct QueryDeviceIds {
    u32 physical_adapter_index;
    u32 vendor, device, sub_vendor, sub_system, revision, bus;
  };
  constexpr u32 kPhysicalAdapterDeviceIds = 31;  // KMTQAITYPE_PHYSICALADAPTERDEVICEIDS, WDDM 2.0
  using Open = LONG(WINAPI*)(OpenAdapterFromLuid*);
  using Query = LONG(WINAPI*)(const QueryAdapterInfo*);
  using Close = LONG(WINAPI*)(const CloseAdapter*);
  const HMODULE gdi = GetModuleHandleW(L"gdi32.dll") != nullptr ? GetModuleHandleW(L"gdi32.dll") : LoadLibraryW(L"gdi32.dll");
  if (gdi == nullptr) return std::nullopt;
  const auto open = reinterpret_cast<Open>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid"));
  const auto query = reinterpret_cast<Query>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo"));
  const auto close = reinterpret_cast<Close>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
  if (open == nullptr || query == nullptr || close == nullptr) return std::nullopt;
  OpenAdapterFromLuid opened{luid, 0};
  if (open(&opened) != 0 || opened.adapter == 0) return std::nullopt;
  QueryDeviceIds ids{};
  const QueryAdapterInfo info{opened.adapter, kPhysicalAdapterDeviceIds, &ids, static_cast<u32>(sizeof ids)};
  const LONG status = query(&info);
  const CloseAdapter closing{opened.adapter};
  close(&closing);
  if (status != 0 || ids.vendor == 0) return std::nullopt;
  return ids.vendor;
}

// The card, as the start reads it for the residency rule, and beside it the count of hardware adapters
// and the driver's version.
void probe_card(Profile& pc) {
  if (const std::optional<start::Card> card = start::first_card()) {
    pc.card = card->name;
    pc.vendor = vendor_of(card->vendor);
    if (card->dedicated_bytes != 0) pc.vram_mb = card->dedicated_bytes >> 20;
    if (card->budget_bytes != 0) pc.budget_mb = card->budget_bytes >> 20;
  }
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || factory == nullptr)
    return;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
    if (adapter == nullptr) break;
    DXGI_ADAPTER_DESC1 desc{};
    if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
      ++pc.cards;
      const std::string name =
          utf8(std::wstring_view(desc.Description, wcsnlen(desc.Description, std::size(desc.Description))));
      if (name == pc.card && !pc.dxgi_vendor && pc.driver.empty())
        if (const std::optional<u32> real = kernel_vendor(desc.AdapterLuid);
            real && vendor_of(*real) != vendor_of(desc.VendorId)) {
          pc.dxgi_vendor = vendor_of(desc.VendorId);
          pc.vendor = vendor_of(*real);
        }
      LARGE_INTEGER version{};
      if (name == pc.card && pc.driver.empty() &&
          SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
        const u64 v = static_cast<u64>(version.QuadPart);
        pc.driver = std::format("{}.{}.{}.{}", (v >> 48) & 0xFFFF, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF);
      }
    }
    adapter->Release();
    adapter = nullptr;
  }
  factory->Release();
}

void probe_processor(Profile& pc) {
  const wchar_t* const key = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
  pc.cpu = trimmed(utf8(reg_text(HKEY_LOCAL_MACHINE, key, L"ProcessorNameString")));
  pc.mhz = reg_dword(HKEY_LOCAL_MACHINE, key, L"~MHz");
  DWORD size = 0;
  GetLogicalProcessorInformationEx(RelationAll, nullptr, &size);
  if (size == 0 || size > (1u << 22)) return;
  const std::unique_ptr<u8[]> buffer(new (std::nothrow) u8[size]);
  if (!buffer) return;
  if (GetLogicalProcessorInformationEx(
          RelationAll, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.get()), &size) == 0)
    return;
  u32 cores = 0;
  u32 threads = 0;
  u32 dies = 0;
  u64 largest = 0;
  int low_class = 256;
  int high_class = -1;
  for (DWORD at = 0; at < size;) {
    const auto* const info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.get() + at);
    if (info->Size == 0) break;
    if (info->Relationship == RelationProcessorCore) {
      ++cores;
      for (WORD g = 0; g < info->Processor.GroupCount; ++g)
        threads += static_cast<u32>(std::popcount(static_cast<u64>(info->Processor.GroupMask[g].Mask)));
      const int c = info->Processor.EfficiencyClass;
      if (c < low_class) low_class = c;
      if (c > high_class) high_class = c;
    } else if (info->Relationship == RelationCache && info->Cache.Level == 3) {
      if (info->Cache.CacheSize > largest) {
        largest = info->Cache.CacheSize;
        dies = 1;
      } else if (info->Cache.CacheSize == largest) {
        ++dies;
      }
    }
    at += info->Size;
  }
  if (cores != 0) {
    pc.cores = cores;
    pc.threads = threads;
    pc.hybrid = high_class > low_class;
  }
  if (dies != 0) pc.dies = dies;
}

void probe_memory(Profile& pc) {
  MEMORYSTATUSEX mem{};
  mem.dwLength = sizeof mem;
  if (GlobalMemoryStatusEx(&mem) == 0) return;
  pc.ram_mb = mem.ullTotalPhys >> 20;
  pc.ram_free_mb = mem.ullAvailPhys >> 20;
  // The commit limit is the memory and the page files together.
  pc.pagefile_mb = mem.ullTotalPageFile > mem.ullTotalPhys ? (mem.ullTotalPageFile - mem.ullTotalPhys) >> 20 : 0;
  // `\??\C:\pagefile.sys`: the first of the files in use.
  std::wstring at = reg_text(HKEY_LOCAL_MACHINE,
                             L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management",
                             L"ExistingPageFiles");
  if (at.starts_with(L"\\??\\")) at.erase(0, 4);
  pc.pagefile_at = utf8(at);
}

// Whether the drive of `folder` seeks: asked of its volume, no access taken.
std::optional<bool> drive_seeks(const Path& folder) {
  wchar_t root[MAX_PATH] = {};
  if (GetVolumePathNameW(folder.c_str(), root, static_cast<DWORD>(std::size(root))) == 0) return std::nullopt;
  wchar_t name[MAX_PATH] = {};
  if (GetVolumeNameForVolumeMountPointW(root, name, static_cast<DWORD>(std::size(name))) == 0) return std::nullopt;
  std::wstring volume(name);
  while (!volume.empty() && volume.back() == L'\\') volume.pop_back();
  const HANDLE handle =
      CreateFileW(volume.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return std::nullopt;
  STORAGE_PROPERTY_QUERY query{};
  query.PropertyId = StorageDeviceSeekPenaltyProperty;
  query.QueryType = PropertyStandardQuery;
  DEVICE_SEEK_PENALTY_DESCRIPTOR answer{};
  DWORD size = 0;
  const BOOL ok = DeviceIoControl(handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, &answer, sizeof answer,
                                  &size, nullptr);
  CloseHandle(handle);
  if (ok == 0 || size < sizeof answer) return std::nullopt;
  return answer.IncursSeekPenalty != FALSE;
}

void probe_display(Profile& pc) {
  DEVMODEW mode{};
  mode.dmSize = sizeof mode;
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) == 0) return;
  pc.display_w = mode.dmPelsWidth;
  pc.display_h = mode.dmPelsHeight;
  if (mode.dmDisplayFrequency > 1) pc.display_hz = mode.dmDisplayFrequency;
}

void probe_windows(Profile& pc) {
  OSVERSIONINFOW version{};
  version.dwOSVersionInfoSize = sizeof version;
  if (RtlGetVersion(&version) == 0) pc.windows_build = version.dwBuildNumber;
  // 2: on, 1: off; absent where the driver does not offer it.
  if (const auto mode =
          reg_dword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode"))
    pc.hags = *mode == 2;
  // Absent: on, Windows' default.
  const std::optional<u32> game_mode =
      reg_dword(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", L"AutoGameModeEnabled");
  pc.game_mode = game_mode.value_or(1) != 0;
  SYSTEM_POWER_STATUS power{};
  if (GetSystemPowerStatus(&power) != 0 && power.ACLineStatus <= 1) pc.on_battery = power.ACLineStatus == 0;
}

std::optional<std::string> env_text(const wchar_t* var) {
  const wchar_t* const value = _wgetenv(var);
  if (value == nullptr) return std::nullopt;
  return utf8(value);
}

// The folder options.ini is in: the one above the program's (the package's layout), if it has the file.
std::optional<Path> options_folder() {
  wchar_t exe[1024];
  const DWORD n = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
  if (n == 0 || n >= std::size(exe)) return std::nullopt;
  const Path folder = Path(std::wstring(exe, n)).parent_path().parent_path();
  std::error_code ec;
  if (!std::filesystem::is_regular_file(folder / "options.ini", ec)) return std::nullopt;
  return folder;
}

}  // namespace

Profile probe(const Path& game_dir) {
  Profile pc;
  probe_card(pc);
  probe_processor(pc);
  probe_memory(pc);
  pc.game_on_hdd = drive_seeks(game_dir);
  probe_display(pc);
  probe_windows(pc);
  return pc;
}

Current current_run(bool series_s) {
  Current now;
  now.mode = gfxmode::current();
  now.mode_chosen = gfxmode::chosen_by_player();
#if defined(LARP_FLAVOR_AMD)
  now.amd_flavor = true;
#endif
  now.series_s = series_s;
  if (const auto off = env_text(L"LARP_NO_ADVISOR")) now.advisor_off = trimmed(*off) == "1";
  now.preload_threads = env_text(L"LARP_PRELOAD_THREADS");
  for (const std::string_view key : {"resolution", "frame_rate", "upscaler", "upscaler_mode", "frame_generation",
                                     "texture_detail", "rt_dynamic_shadows", "bvh_quality"}) {
    if (std::optional<std::string> value = hle::settings::running_text(key))
      now.settings.emplace(std::string(key), std::move(*value));
  }
  return now;
}

Report check(const Path& game_dir, const Current& now) {
  Report report;
  LARGE_INTEGER frequency{};
  LARGE_INTEGER began{};
  LARGE_INTEGER ended{};
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&began);
  report.pc = probe(game_dir);
  QueryPerformanceCounter(&ended);
  const double ticks = static_cast<double>(ended.QuadPart - began.QuadPart);
  report.probe_ms = frequency.QuadPart > 0 ? ticks * 1000.0 / static_cast<double>(frequency.QuadPart) : 0.0;
  report.now = now;
  report.advice = recommend(report.pc, now);
  return report;
}

void run(const Path& title_exe, bool series_s) {
  const Report report =
      check(title_exe.has_parent_path() ? title_exe.parent_path() : Path("."), current_run(series_s));
  const Profile& pc = report.pc;
  const Current& now = report.now;
  const Advice& advice = report.advice;
  const double ms = report.probe_ms;
  for (const std::string& line : block(pc, now, advice)) std::printf("%s\n", line.c_str());
  std::fflush(stdout);
  for (const std::string& line : advisor_lines(pc, now, advice)) std::fprintf(stderr, "%s\n", line.c_str());
  std::fflush(stderr);

  std::string written = "not written (no options.ini above the program's folder)";
  if (const std::optional<Path> folder = options_folder()) {
    const Path file = *folder / "recommended-settings.txt";
    const std::string text = file_text(pc, now, advice);
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    written = out ? "written" : "could not be written";
  }
  log_text(Level::Info, "larp::run",
           std::format("system check: {:.1f} ms; recommended graphics_mode {} ({}), {} thing(s) to change, {} note(s); "
                       "recommended-settings.txt {}",
                       ms, gfxmode::name(advice.mode),
                       advice.mode_why.empty() ? "nothing asks for another" : advice.mode_why, advice.items.size(),
                       advice.notes.size(), written));
}

}  // namespace larp::app::syscheck

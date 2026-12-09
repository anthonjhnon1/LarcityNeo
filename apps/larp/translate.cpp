#include "translate.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "larp/core/config.h"
#include "larp/core/hash.h"
#include "larp/game/sgd5.h"
#include "larp/shader/dxbc.h"
#include "larp/shader/emit/emit.h"
#include "larp/shader/emit/validator.h"
#include "larp/shader/emit/wave.h"
#include "larp/shader/native.h"

namespace larp::app::translate {

namespace {

constexpr u64 kMaxFile = u64{2} << 30;

std::string utf8(const Path& p) {
  const std::u8string s = p.u8string();
  return std::string(s.begin(), s.end());
}

Path from_utf8(std::string_view s) {
  return Path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

void write_line(std::FILE* f, std::string_view line) {
  if (!line.empty()) std::fwrite(line.data(), 1, line.size(), f);
  std::fputc('\n', f);
}

std::string hex_prefix(const std::array<u8, 32>& h, usize chars) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(chars);
  for (usize i = 0; i < chars && (i / 2) < h.size(); ++i) {
    const u8 b = h[i / 2];
    out.push_back(kHex[(i & 1u) == 0 ? (b >> 4) : (b & 0xFu)]);
  }
  return out;
}

std::string_view stage_name(shader::HwStage stage) noexcept {
  switch (stage) {
    case shader::HwStage::Ls: return "Ls";
    case shader::HwStage::Hs: return "Hs";
    case shader::HwStage::Es: return "Es";
    case shader::HwStage::Gs: return "Gs";
    case shader::HwStage::Vs: return "Vs";
    case shader::HwStage::Ps: return "Ps";
    case shader::HwStage::Ms: return "Ms";
    case shader::HwStage::Cs: return "Cs";
  }
  return "?";
}

struct Source {
  bool packed = false;
  usize offset = 0;
  std::span<const u8> raw_data;
  sgd5::Record record{};

  [[nodiscard]] std::optional<std::vector<u8>> bytes() const {
    if (!packed) return std::vector<u8>(raw_data.begin(), raw_data.end());
    return record.unpack();
  }

  [[nodiscard]] std::string label() const {
    if (!packed) return std::format("@{:#x}", offset);
    return std::format("@{:#x} {}", record.offset, record.name.value_or("?"));
  }
};

std::vector<Source> find_sources(std::span<const u8> data) {
  std::vector<Source> out;
  if (sgd5::is_sgd5(data)) {
    for (const sgd5::Record& r : sgd5::records(data)) {
      Source s;
      s.packed = true;
      s.offset = r.offset;
      s.record = r;
      out.push_back(s);
    }
  }
  constexpr u8 kMagic[4] = {'D', 'X', 'B', 'C'};
  for (usize pos = 0; pos + 4 <= data.size(); ++pos) {
    if (std::memcmp(data.data() + pos, kMagic, 4) != 0) continue;
    const auto parsed = shader::Container::parse(data.subspan(pos));
    if (!parsed) continue;
    Source s;
    s.packed = false;
    s.offset = pos;
    s.raw_data = data.subspan(pos, parsed->size);
    out.push_back(s);
  }
  return out;
}

struct Tally {
  usize containers = 0;
  usize duplicates = 0;
  usize programs = 0;
  usize emit_programs = 0;
  usize emitted = 0;
  usize validated = 0;
  usize cs_programs = 0;
  usize cs_emitted = 0;
  usize cs_validated = 0;
  usize ms_programs = 0;
  usize ms_emitted = 0;
  usize ms_validated = 0;
  usize live_quads = 0;
  std::array<usize, 2> live_quad_kills{};
  usize live_quads_before = 0;
  usize lds_split = 0;
  std::array<usize, 2> lds_meetings{};
  std::map<std::string, std::pair<usize, std::string>> failed;
  bool list = false;
  std::vector<std::string> lines;

  void fail(const std::string& reason, const std::string& example) {
    if (list) lines.push_back(std::format("{}  {}", example, reason));
    auto& entry = failed[reason];
    if (entry.first == 0) entry.second = example;
    ++entry.first;
  }

  void merge(Tally&& other) {
    containers += other.containers;
    duplicates += other.duplicates;
    programs += other.programs;
    emit_programs += other.emit_programs;
    emitted += other.emitted;
    validated += other.validated;
    cs_programs += other.cs_programs;
    cs_emitted += other.cs_emitted;
    cs_validated += other.cs_validated;
    ms_programs += other.ms_programs;
    ms_emitted += other.ms_emitted;
    ms_validated += other.ms_validated;
    live_quads += other.live_quads;
    live_quad_kills[0] += other.live_quad_kills[0];
    live_quad_kills[1] += other.live_quad_kills[1];
    live_quads_before += other.live_quads_before;
    lds_split += other.lds_split;
    lds_meetings[0] += other.lds_meetings[0];
    lds_meetings[1] += other.lds_meetings[1];
    for (auto& [reason, info] : other.failed) {
      auto& dst = failed[reason];
      if (dst.first == 0) dst.second = std::move(info.second);
      dst.first += info.first;
    }
    lines.insert(lines.end(), std::make_move_iterator(other.lines.begin()),
                 std::make_move_iterator(other.lines.end()));
  }
};

usize& stage_counter(Tally& t, shader::HwStage stage, usize which) {
  if (stage == shader::HwStage::Cs) return which == 0 ? t.cs_programs : (which == 1 ? t.cs_emitted : t.cs_validated);
  if (stage == shader::HwStage::Ms) return which == 0 ? t.ms_programs : (which == 1 ? t.ms_emitted : t.ms_validated);
  return which == 0 ? t.emit_programs : (which == 1 ? t.emitted : t.validated);
}

void translate_one(const Source& source, std::string_view path_str, std::mutex& seen_mu,
                   std::set<std::array<u8, 32>>& seen, Tally& t, std::optional<shader::emit::Validator>& validator) {
  const std::string base_ex = std::format("{}{}", path_str, source.label());
  const auto bytes = source.bytes();
  if (!bytes) {
    t.fail("corrupt record", base_ex);
    return;
  }
  const std::string hash = hex_prefix(blake3_256(*bytes), 16);
  const std::string hashed_ex = std::format("{} #{}", base_ex, hash);
  ++t.containers;

  const auto container = shader::Container::parse(*bytes);
  if (!container) {
    t.fail("no DXIL part (SM5 or older)", hashed_ex);
    return;
  }
  const shader::Part* const dxil = container->part(shader::fourcc::kDxil);
  if (dxil == nullptr) {
    t.fail("no DXIL part (SM5 or older)", hashed_ex);
    return;
  }

  const std::array<u8, 32> code_hash = blake3_256(dxil->data);
  const std::string code8 = hex_prefix(code_hash, 8);
  const std::string ex = std::format("{} ~{}", hashed_ex, code8);
  {
    std::lock_guard lock(seen_mu);
    if (!seen.insert(code_hash).second) {
      ++t.duplicates;
      if (t.list) t.lines.push_back(std::format("{}  duplicate", ex));
      return;
    }
  }

  const auto progs = shader::native_programs(dxil->data);
  if (!progs) {
    t.fail(progs.error().message(), ex);
    return;
  }
  if (progs->empty()) return;

  ++t.programs;
  const shader::HwStage stage = progs->front().stage;
  const std::string label = std::format("{} {}", ex, stage_name(stage));
  ++stage_counter(t, stage, 0);

  auto res = shader::emit::translate(*bytes);
  if (!res) {
    t.fail(std::format("emit: {}", res.error().message()), label);
    return;
  }

  ++stage_counter(t, res->stage, 1);
  if (const auto fb = shader::emit::live_quads_fell_back(); fb.has_value()) {
    ++t.live_quads_before;
    if (t.list) {
      t.lines.push_back(
          std::format("{}  killed lanes leave at the kill, as before ({})", label, fb->message()));
    }
  }
  const auto [by_quad, on] = shader::emit::live_quads_lowered();
  if (by_quad + on > 0) {
    ++t.live_quads;
    t.live_quad_kills[0] += by_quad;
    t.live_quad_kills[1] += on;
    if (t.list) {
      t.lines.push_back(std::format("{}  killed lanes go on with their quad: {} kills a quad without a live lane "
                                    "leaves at, {} every lane goes on past",
                                    label, by_quad, on));
    }
  }
  const auto [made, left] = res->lds_meetings;
  if (made + left > 0) {
    ++t.lds_split;
    t.lds_meetings[0] += made;
    t.lds_meetings[1] += left;
    if (t.list) t.lines.push_back(std::format("{}  LDS meetings: {} made, {} left out", label, made, left));
  }

  if (validator.has_value()) {
    if (const auto ok = validator->validate(res->dxil); ok) {
      ++stage_counter(t, res->stage, 2);
    } else {
      t.fail(std::format("validate: {}", ok.error()), label);
      return;
    }
  }

  if (t.list) t.lines.push_back(std::format("{}  ok ({} B)", label, res->dxil.size()));
}

}  // namespace

std::optional<u32> parse_host_max_wave(std::optional<std::string_view> value) noexcept {
  if (!value) return std::nullopt;
  std::string_view s = *value;
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  if (s.empty()) return std::nullopt;
  u32 n = 0;
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (ec != std::errc{} || end != s.data() + s.size() || n == 0) return std::nullopt;
  return n;
}

std::expected<std::vector<Path>, std::string> resolve_roots(const std::vector<std::string>& paths) {
  std::vector<Path> roots;
  if (paths.empty()) {
    const Result<Config> cfg = Config::load();
    if (!cfg) return std::unexpected(std::format("reading configuration: {}", errc_text(cfg.error().code)));
    if (!cfg->game_dir) return std::unexpected("no paths given and LARP_GAME_DIR is not set");
    roots.push_back(*cfg->game_dir);
  } else {
    roots.reserve(paths.size());
    for (const std::string& p : paths) roots.push_back(from_utf8(p));
  }
  for (const Path& root : roots) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec) || ec) {
      return std::unexpected(std::format("opening scan root {}", utf8(root)));
    }
  }
  return roots;
}

int run(const TranslateArgs& args, std::FILE* out, std::FILE* err) {
  if (args.pipelines) {
    write_line(err, "Error: --pipelines is not supported in the C++ build yet (emit::host::Host is not ported)");
    return 1;
  }

  const auto roots = resolve_roots(args.paths);
  if (!roots) {
    write_line(err, std::format("Error: {}", roots.error()));
    return 1;
  }

  if (const char* const env = std::getenv("LARP_HOST_MAX_WAVE")) {
    if (const auto n = parse_host_max_wave(std::string_view(env))) {
      shader::emit::set_host_max_wave(*n);
    }
  }

  std::optional<std::wstring> dll;
  if (args.validate) {
    dll = shader::emit::Validator::default_path();
    auto probe = shader::emit::Validator::load(dll ? std::optional<std::wstring_view>(*dll) : std::nullopt);
    if (!probe) {
      write_line(err, std::format("Error: {}", probe.error()));
      return 1;
    }
    write_line(out, std::format("validator    {}", dll ? utf8(Path(*dll)) : std::string("dxil.dll")));
  }

  const usize threads = std::max<usize>(
      1, args.jobs.value_or(std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() : 4u));

  std::mutex seen_mu;
  std::set<std::array<u8, 32>> seen;
  std::mutex total_mu;
  Tally total;
  total.list = args.list;

  const auto scan_file = [&](const Path& path) {
    std::error_code ec;
    const u64 file_size = std::filesystem::file_size(path, ec);
    if (ec || file_size > kMaxFile) return;
    std::ifstream in(path, std::ios::binary);
    if (!in) return;
    std::vector<u8> data(static_cast<usize>(file_size));
    if (!data.empty() && !in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(file_size))) {
      return;
    }
    const std::vector<Source> jobs = find_sources(data);
    if (jobs.empty()) return;

    const std::string path_str = utf8(path);
    std::atomic<usize> next{0};
    const usize worker_count = std::min(threads, jobs.size());
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    for (usize w = 0; w < worker_count; ++w) {
      workers.emplace_back([&] {
        Tally local;
        local.list = args.list;
        std::optional<shader::emit::Validator> val;
        if (args.validate) {
          if (auto loaded =
                  shader::emit::Validator::load(dll ? std::optional<std::wstring_view>(*dll) : std::nullopt)) {
            val.emplace(std::move(*loaded));
          }
        }
        while (true) {
          const usize idx = next.fetch_add(1, std::memory_order_relaxed);
          if (idx >= jobs.size()) break;
          translate_one(jobs[idx], path_str, seen_mu, seen, local, val);
        }
        std::lock_guard lock(total_mu);
        total.merge(std::move(local));
      });
    }
    for (std::thread& w : workers) w.join();
  };

  for (const Path& root : *roots) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(root, ec) && !ec) {
      scan_file(root);
      continue;
    }
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    while (!ec && it != end) {
      std::error_code f_ec;
      if (it->is_regular_file(f_ec) && !f_ec) scan_file(it->path());
      it.increment(ec);
    }
  }

  write_line(out, std::format("containers   {} ({} duplicates skipped)", total.containers, total.duplicates));
  write_line(out, std::format("DXIL         {} emitted of {} vertex and pixel programs; {} validated", total.emitted,
                              total.emit_programs, total.validated));
  write_line(out, std::format("             {} emitted of {} compute programs; {} validated", total.cs_emitted,
                              total.cs_programs, total.cs_validated));
  write_line(out, std::format("             {} emitted of {} mesh programs; {} validated", total.ms_emitted,
                              total.ms_programs, total.ms_validated));
  write_line(out, std::format("live quads   {} pixel programs whose killed lanes go on with their quad "
                              "({} kills a quad without a live lane leaves at, {} every lane goes on past); "
                              "{} translated with them leaving at the kill, as before",
                              total.live_quads, total.live_quad_kills[0], total.live_quad_kills[1],
                              total.live_quads_before));
  write_line(out, std::format("LDS meetings {} compute programs whose console waves are two host waves meeting "
                              "around their LDS accesses: {} meetings made, {} left out",
                              total.lds_split, total.lds_meetings[0], total.lds_meetings[1]));

  std::sort(total.lines.begin(), total.lines.end());
  for (const std::string& l : total.lines) write_line(out, l);

  std::vector<std::pair<std::string, std::pair<usize, std::string>>> failed(total.failed.begin(), total.failed.end());
  std::sort(failed.begin(), failed.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
  for (const auto& [reason, info] : failed) {
    write_line(out, std::format("  {:>7}  {}  (e.g. {})", info.first, reason, info.second));
  }
  return 0;
}

}  // namespace larp::app::translate

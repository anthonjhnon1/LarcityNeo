// stall.rs: its own test of LARP_STALL_S's value; the notes and their
// putting back; the locks' takers; when the watcher speaks; the report and
// its file; the hooks install() fills.
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#include "check.h"
#include "larp/gpu/frame.h"
#include "larp/gpu/pipeline.h"
#include "larp/gpu/queue.h"
#include "larp/gpu/stall.h"

using namespace larp;
namespace st = larp::gpu::stall;
using st::Doing;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

bool has(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST(gpu_stall_parse_stall_s_reads_a_padded_number_and_defaults_to_20) {
  CK(st::detail::parse_stall_s(std::nullopt) == 20);
  CK(st::detail::parse_stall_s(std::string_view("30")) == 30);
  CK(st::detail::parse_stall_s(std::string_view(" 30 ")) == 30);
  CK(st::detail::parse_stall_s(std::string_view("0 ")) == 0);  // a padded 0 still turns it off
  CK(st::detail::parse_stall_s(std::string_view("soon")) == 20);
  CK(st::detail::parse_stall_s(std::string_view("-1")) == 20);
  CK(st::detail::parse_stall_s(std::string_view("+7")) == 7 && st::detail::parse_stall_s(std::string_view("+")) == 20);
  CK(st::detail::parse_stall_s(std::string_view("99999999999999999999")) == 20);
}

TEST(gpu_stall_notes_put_back_when_they_go) {
  CK(st::detail::from(7) == Doing::CardWait && st::detail::from(11) == Doing::PipelineMake &&
     st::detail::from(12) == Doing::Nothing);
  CK(st::name(Doing::LineWait) == "LineWait");
  // Run on a thread of its own: a fresh slot.
  std::thread([] {
    const auto empty = st::detail::mine();
    REQUIRE(empty.has_value());
    CK(empty->thread == GetCurrentThreadId() && empty->what == 0);
    {
      st::Noted outer = st::doing(Doing::CardWait, 0x1234);
      CK(st::detail::mine()->what == static_cast<u32>(Doing::CardWait) && st::detail::mine()->arg == 0x1234);
      {
        st::Noted inner = st::doing(Doing::GuardsLock, 0);
        CK(st::detail::mine()->what == static_cast<u32>(Doing::GuardsLock));
        st::Noted moved = std::move(inner);  // a moved note puts back once
      }
      CK(st::detail::mine()->what == static_cast<u32>(Doing::CardWait) && st::detail::mine()->arg == 0x1234);
    }
    CK(st::detail::mine()->what == 0);
  }).join();
  // The locks' takers.
  std::thread([] {
    st::took(1);
    CK(st::detail::taker(1)[0] == GetCurrentThreadId());
  }).join();
}

TEST(gpu_stall_the_watcher_says_at_the_time_and_three_times_it) {
  st::detail::Watch w{5, 0, 0};
  CK(st::detail::look(w, 5, 19'999, 20) == 0);
  CK(st::detail::look(w, 5, 20'000, 20) == 1);
  CK(st::detail::look(w, 5, 30'000, 20) == 0 && st::detail::look(w, 5, 59'999, 20) == 0);
  CK(st::detail::look(w, 5, 60'000, 20) == 2);
  CK(st::detail::look(w, 5, 900'000, 20) == 0);  // twice per stall at most
  // A new frame starts it over.
  CK(st::detail::look(w, 6, 1'000'000, 20) == 0 && w.frame == 6 && w.since_ms == 1'000'000 && w.said == 0);
  CK(st::detail::look(w, 6, 1'020'000, 20) == 1);
}

TEST(gpu_stall_the_report_and_its_file) {
  st::set_stall_hooks(st::StallHooks{
      .host_tick = nullptr,
      .host_submitting_now = [] { return std::string("between submissions"); },
      .watch_locks_state = [] { return st::LocksState{true, false, "spans: none"}; },
  });
  const auto dir = std::filesystem::temp_directory_path() / ("larp-stall-" + std::to_string(GetCurrentProcessId()));
  std::filesystem::create_directories(dir);
  SetEnvironmentVariableW(L"LARP_DATA_DIR", dir.c_str());
  std::thread([] {
    SetThreadDescription(GetCurrentThread(), L"stall-test-waiter");
    st::Noted n = st::doing(Doing::LineWait, 0xabc);
    const auto lines = st::detail::report("testing");
    REQUIRE(!lines.empty());
    CK(has(lines[0], "stall: testing; between submissions; ") && has(lines[0], "threads of ours noted a wait (") &&
       has(lines[0], "guards' lock held (last taken by thread ") && has(lines[0], "journal's free (") &&
       has(lines[0], "); spans: none"));
    bool mine = false;
    for (const auto& l : lines) mine |= has(l, "\"stall-test-waiter\": LineWait at 0xabc for ");
    CK(mine);
    st::say("testing");
  }).join();
  SetEnvironmentVariableW(L"LARP_DATA_DIR", nullptr);
  std::ifstream file(dir / "stalls.log");
  std::stringstream text;
  text << file.rdbuf();
  file.close();
  CK(has(text.str(), "stall: testing; between submissions; ") && has(text.str(), "\n  thread ") &&
     has(text.str(), "LineWait at 0xabc"));
  std::filesystem::remove_all(dir);
  st::set_stall_hooks({});
}

TEST(gpu_stall_install_fills_the_callers_hooks) {
  const auto frame_before = gpu::frame::frame_hooks();
  const auto pipeline_before = gpu::pipeline::pipeline_hooks();
  const auto queue_before = gpu::queue::queue_hooks();
  st::install();
  CK(gpu::frame::frame_hooks().stall_start != nullptr);
  CK(gpu::frame::frame_hooks().host_tick == frame_before.host_tick);
  const auto doing = gpu::pipeline::pipeline_hooks().stall_doing;
  const auto idle = gpu::queue::queue_hooks().stall_idle;
  REQUIRE(doing != nullptr && idle != nullptr);
  std::thread([&] {
    doing(gpu::pipeline::Doing::PipelineMake, 42, true);
    CK(st::detail::mine()->what == static_cast<u32>(Doing::PipelineMake) && st::detail::mine()->arg == 42);
    idle(true);
    CK(st::detail::mine()->what == static_cast<u32>(Doing::Idle));
    idle(false);
    CK(st::detail::mine()->what == static_cast<u32>(Doing::PipelineMake));
    doing(gpu::pipeline::Doing::PipelineMake, 42, false);
    CK(st::detail::mine()->what == 0);
    idle(false);  // an end with nothing begun: nothing
    CK(st::detail::mine()->what == 0);
  }).join();
  gpu::frame::set_frame_hooks(frame_before);
  gpu::pipeline::set_pipeline_hooks(pipeline_before);
  gpu::queue::set_queue_hooks(queue_before);
}

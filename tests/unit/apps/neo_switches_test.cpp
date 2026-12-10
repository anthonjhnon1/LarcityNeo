// apps/larp neo_switches.h: the switch file's reading and what the Neo switches set of the released
// layer's own variables. Every switch is off when nothing is set.
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "check.h"
#include "../../../apps/larp/neo_switches.h"

using namespace larp;
namespace neo = larp::app::neo;

namespace {

neo::Env env_of(std::map<std::string, std::string, std::less<>> vars) {
  return [vars = std::move(vars)](std::string_view var) -> std::optional<std::string> {
    const auto at = vars.find(var);
    return at == vars.end() ? std::nullopt : std::optional<std::string>(at->second);
  };
}

using Set = std::vector<std::pair<std::string_view, std::string_view>>;

}  // namespace

TEST(neo_switches_table_names_each_switch_once) {
  const auto all = neo::switches();
  REQUIRE((all.size() == 13));
  for (usize i = 0; i < all.size(); ++i) {
    REQUIRE(all[i].var.starts_with("LARP_NEO_"));
    REQUIRE(!all[i].unset.empty() && !all[i].reader.empty() && !all[i].what.empty());
    for (usize j = i + 1; j < all.size(); ++j) REQUIRE((all[i].var != all[j].var));
  }
}

TEST(neo_switch_file_takes_larp_variables_only) {
  std::vector<std::string> bad;
  const auto lines = neo::switch_lines(
      "\xEF\xBB\xBF# a measurement leg\r\n"
      "LARP_CARD_TIMES=1\r\n"
      "  LARP_LOG = info,larp_gpu::host=debug  # the card clock's split\n"
      "\n"
      "PATH=C:\\evil\n"
      "LARP_=1\n"
      "larp_lower=1\n"
      "LARP_NEO_PIPELINES_AHEAD\n"
      "LARP_EMPTY=\n",
      &bad);
  REQUIRE((lines.size() == 3));
  REQUIRE((lines[0].first == "LARP_CARD_TIMES" && lines[0].second == "1"));
  REQUIRE((lines[1].first == "LARP_LOG" && lines[1].second == "info,larp_gpu::host=debug"));
  REQUIRE((lines[2].first == "LARP_EMPTY" && lines[2].second.empty()));
  REQUIRE((bad.size() == 4));
  REQUIRE((bad[0] == "PATH=C:\\evil"));
  REQUIRE((neo::switch_lines("").empty()));
  REQUIRE((neo::switch_lines("# nothing\n\n").empty()));
}

TEST(neo_card_budget_switch_is_a_number_of_megabytes) {
  REQUIRE((!neo::card_budget_of(std::nullopt, 100000)));
  REQUIRE((neo::card_budget_of("6749", 100000) == 6749u));
  REQUIRE((neo::card_budget_of(" 6749 ", 100000) == 6749u));
  REQUIRE((!neo::card_budget_of("0", 100000)));
  REQUIRE((!neo::card_budget_of("default", 100000)));
  REQUIRE((!neo::card_budget_of("200000", 100000)));
  REQUIRE((!neo::card_budget_of("-500", 100000)));
}

TEST(neo_switches_unset_set_nothing) {
  std::vector<std::string> notes;
  REQUIRE((neo::derived(env_of({}), {.ram_gib = 127, .commit_headroom_gib = 200}, &notes).empty()));
  REQUIRE((notes.empty()));
  // Off values are off too.
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_WORLD_LOAD", "0"}, {"LARP_NEO_KEEP_ALL_RAM_GB", "0"}}),
                       {.ram_gib = 127, .commit_headroom_gib = 200}, &notes)
              .empty()));
  REQUIRE((notes.empty()));
}

TEST(neo_keep_world_load_sets_the_layers_variable_unless_it_is_set) {
  const neo::Machine pc{.ram_gib = 31, .commit_headroom_gib = 20};
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_WORLD_LOAD", " 1 "}}), pc) == Set{{"LARP_KEEP_WORLD_LOAD", "1"}}));
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_WORLD_LOAD", "on"}}), pc) == Set{{"LARP_KEEP_WORLD_LOAD", "1"}}));
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_WORLD_LOAD", "yes"}}), pc).empty()));
  // The layer's own variable, set by hand, stands (0 too).
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_WORLD_LOAD", "1"}, {"LARP_KEEP_WORLD_LOAD", "0"}}), pc).empty()));
}

TEST(neo_keep_all_needs_the_memory_and_the_commit_headroom) {
  const Set keep{{"LARP_KEEP_GRAPHICS_PIPELINES", "1"}};
  const auto asked = [](std::string_view value, neo::Machine pc, std::vector<std::string>* notes = nullptr) {
    return neo::derived(env_of({{"LARP_NEO_KEEP_ALL_RAM_GB", std::string(value)}}), pc, notes);
  };
  // A PC sold with 64 GB reports 63.
  REQUIRE((asked("1", {.ram_gib = 63, .commit_headroom_gib = 80}) == keep));
  REQUIRE((asked("64", {.ram_gib = 63, .commit_headroom_gib = 80}) == keep));
  REQUIRE((asked("64", {.ram_gib = 127, .commit_headroom_gib = 64}) == keep));
  std::vector<std::string> notes;
  REQUIRE((asked("64", {.ram_gib = 31, .commit_headroom_gib = 80}, &notes).empty()));
  REQUIRE((notes.size() == 1 && notes[0].find("under 64") != std::string::npos));
  notes.clear();
  REQUIRE((asked("64", {.ram_gib = 63, .commit_headroom_gib = 40}, &notes).empty()));
  REQUIRE((notes.size() == 1 && notes[0].find("commit headroom") != std::string::npos));
  // A lower bar can be named, not under 32; other texts are said and ignored.
  REQUIRE((asked("32", {.ram_gib = 31, .commit_headroom_gib = 80}) == keep));
  notes.clear();
  REQUIRE((asked("16", {.ram_gib = 127, .commit_headroom_gib = 200}, &notes).empty()));
  REQUIRE((asked("lots", {.ram_gib = 127, .commit_headroom_gib = 200}, &notes).empty()));
  REQUIRE((notes.size() == 2));
  // The layer's own variable, set by hand, stands.
  REQUIRE((neo::derived(env_of({{"LARP_NEO_KEEP_ALL_RAM_GB", "1"}, {"LARP_KEEP_GRAPHICS_PIPELINES", "0"}}),
                       {.ram_gib = 127, .commit_headroom_gib = 200})
              .empty()));
}

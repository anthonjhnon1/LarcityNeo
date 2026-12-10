// The settings menu over the game (larp/hle/settings_menu.h): the texts, the
// wrapping, the input kept from the title after the close (the Rust's own
// tests of settings/menu.rs at 06c7b857), and the classic panel driven
// through a settings file: its rows, the cursor, the value stepping, the
// file written at a change and what the layer is given.
#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/core/base.h"
#include "larp/game/hooks.h"
#include "larp/game/settings.h"
#include "larp/hle/modules/gameinput/controls.h"
#include "larp/hle/modules/gameinput/mouse.h"
#include "larp/hle/pending.h"
#include "larp/hle/settings.h"
#include "larp/hle/settings_menu.h"

using namespace larp;
namespace settings = larp::hle::settings;
namespace menu = larp::hle::settings::menu;
namespace gs = larp::game::settings;
using menu::Band;
using menu::Panel;
using menu::Row;
using menu::Span;
using menu::Tone;
using menu::detail::Instant;
using menu::detail::Swallow;
using std::chrono::milliseconds;

namespace {

struct Dir {
  std::filesystem::path path;
  explicit Dir(const char* name)
      : path(std::filesystem::temp_directory_path() / (std::string(name) + std::to_string(GetCurrentProcessId()))) {
    std::filesystem::create_directories(path);
  }
  ~Dir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void write(const std::filesystem::path& path, std::string_view text) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void clear_settings_env() {
  for (const gs::Setting& s : gs::SETTINGS)
    if (s.env) _putenv_s(std::string(*s.env).c_str(), "");
  _putenv_s("LARP_NATIVE_OUTPUT", "");
  _putenv_s("LARP_NATIVE_SIZE", "");
}

// What the menu gave its host.
int g_shows = 0;
int g_hides = 0;
std::optional<Panel> g_panel;
std::vector<u8> g_reflex;
bool g_upscaler_live = false;
bool g_first_person = false;

menu::Host capture_host() {
  return menu::Host{
      .show =
          [](const Panel& p) {
            ++g_shows;
            g_panel = p;
          },
      .hide =
          [] {
            ++g_hides;
            g_panel.reset();
          },
      .status = [](gs::Target::Tag target) -> std::string {
        return target == gs::Target::Tag::Reflex ? "Reflex: a status line" : "";
      },
      .upscaler_live = [] { return g_upscaler_live; },
      .first_person_set = [](bool on) { g_first_person = on; },
      .first_person_on = [] { return g_first_person; },
  };
}

// The options of the Picture page, in the table's order.
std::vector<const gs::Setting*> picture() {
  std::vector<const gs::Setting*> list;
  for (const gs::Setting& s : gs::SETTINGS)
    if (s.page == gs::Page::Picture) list.push_back(&s);
  return list;
}

usize picture_index(std::string_view key) {
  const auto list = picture();
  for (usize i = 0; i < list.size(); ++i)
    if (list[i]->key == key) return i;
  return static_cast<usize>(-1);
}

// A settings file loaded, the menu closed, the host capturing.
struct Loaded {
  Dir dir{"larp_settings_menu_"};
  std::filesystem::path path = dir.path / "settings.ini";
  Instant now = Instant{} + std::chrono::hours(1);
  explicit Loaded(std::string_view text) {
    clear_settings_env();
    write(path, text);
    g_shows = g_hides = 0;
    g_panel.reset();
    g_reflex.clear();
    g_upscaler_live = false;
    g_first_person = false;
    menu::set_host(capture_host());
    settings::detail::reset_for_test();
    settings::set_layer(settings::Layer{.reflex_set = [](u8 mode) { g_reflex.push_back(mode); }});
    settings::load(path);
    menu::detail::reset_for_test();
    g_reflex.clear();
  }
  ~Loaded() {
    settings::detail::reset_for_test();
    settings::set_layer({});
    menu::set_host({});
    menu::detail::reset_for_test();
  }
  // One press: held for a poll, then let go for one, 10 ms apart.
  bool press(u32 action, std::initializer_list<u8> vks = {}) {
    const std::vector<u8> keys(vks);
    now += milliseconds(10);
    const bool taken = menu::detail::input_at(action, 0, keys, now);
    now += milliseconds(10);
    (void)menu::detail::input_at(0, 0, {}, now);
    return taken;
  }
  void presses(u32 action, usize count) {
    for (usize i = 0; i < count; ++i) (void)press(action);
  }
};

const Span* span_at(const Row& row, u16 column) {
  for (const Span& s : row.spans)
    if (s.column == column) return &s;
  return nullptr;
}

std::string text_at(const Row& row, u16 column) {
  const Span* const s = span_at(row, column);
  return s != nullptr ? s->text : std::string("<none>");
}

// The classic panel's rows: the title, the page's line, a rule, fourteen
// options, a rule, two lines about the option, two of when it takes effect,
// the status line, a rule and the hints.
constexpr usize kRows = 25;
constexpr usize kFirstOption = 3;
constexpr usize kAbout = 18;
constexpr usize kEffect = 20;
constexpr usize kStatus = 22;
constexpr usize kHints = 24;

const Row* selected_row(const Panel& p) {
  for (const Row& r : p.rows)
    if (r.band == Band::Selected) return &r;
  return nullptr;
}

}  // namespace

TEST(settings_menu_texts_are_the_released_english_catalogue) {
  namespace texts = menu::texts;
  CHECK(texts::text("menu.title") == "Settings");
  CHECK(texts::text("menu.hints.browse") ==
        "Up/Down move   Left/Right page   A/Enter change   B/Esc close   F10 hide");
  CHECK(texts::text("advisor.nv_heap_fix").starts_with("[advisor] Fix once"));
  CHECK(texts::lookup("setting.reflex.label") == std::optional<std::string_view>("NVIDIA Reflex"));
  // A key the catalogue does not have: none, and the key itself as its text.
  CHECK(!texts::lookup("menu.page.controls").has_value());
  CHECK(texts::text("no.such.key") == "no.such.key");
  CHECK(texts::lookup("setting.frame_rate.about") ==
        std::optional<std::string_view>("Frames a second the title aims for: the frame interval it asks for and the "
                                        "least step of its game clock."));
}

TEST(settings_menu_text_places_are_filled_as_i18n_format) {
  namespace texts = menu::texts;
  const std::string_view two[] = {"LARP_REFLEX", "boost"};
  CHECK(texts::format("menu.effect.env", two) ==
        "Fixed by LARP_REFLEX=boost in the environment; the file's value is not used.");
  CHECK(texts::format_template("{1} then {0}, {0}", two) == "boost then LARP_REFLEX, LARP_REFLEX");
  // A place without a value, a brace that is no place, and an open one stay.
  CHECK(texts::format_template("{2} {x} {} { {0", two) == "{2} {x} {} { {0");
  CHECK(texts::format_template("a {0", two) == "a {0");
  CHECK(texts::format_template("{+1}", two) == "boost");
  CHECK(texts::format_template("{-1}", two) == "{-1}");
  CHECK(texts::format_template("", two).empty());
}

TEST(settings_menu_display_width_counts_wide_characters_twice) {
  namespace texts = menu::texts;
  CHECK(texts::display_width("") == 0);
  CHECK(texts::display_width("Settings") == 8);
  // Latin letters with accents are one column, CJK two.
  CHECK(texts::display_width("Fran\303\247ais") == 8);
  CHECK(texts::display_width("\347\256\200\344\275\223\344\270\255\346\226\207") == 8);
  CHECK(texts::char_width(U'A') == 1 && texts::char_width(U'中') == 2 && texts::char_width(U'！') == 2);
  CHECK(texts::char_width(U'Р') == 1);
  // A byte that is no text counts as one character.
  CHECK(texts::display_width("a\377b") == 3);
}

TEST(settings_menu_wrap_breaks_at_words_and_long_runs_at_characters) {
  using menu::detail::wrap;
  CHECK(wrap("", 10) == std::vector<std::string>{""});
  CHECK(wrap("one two", 10) == std::vector<std::string>{"one two"});
  CHECK((wrap("one  two\tthree four", 9) == std::vector<std::string>{"one two", "three", "four"}));
  // A word of exactly the width fills a line.
  CHECK((wrap("abcde fghij k", 5) == std::vector<std::string>{"abcde", "fghij", "k"}));
  // A run longer than a line starts on the current line when a character
  // still fits after a space, and breaks at characters.
  CHECK((wrap("ab cdefghij", 4) == std::vector<std::string>{"ab c", "defg", "hij"}));
  CHECK((wrap("abcd efghij", 4) == std::vector<std::string>{"abcd", "efgh", "ij"}));
  // Wide characters take two columns each.
  CHECK((wrap("\344\270\255\346\226\207\344\270\255\346\226\207\344\270\255", 4) ==
         std::vector<std::string>{"\344\270\255\346\226\207", "\344\270\255\346\226\207", "\344\270\255"}));
  // The reflex option's description in the panel's 74 columns.
  const std::vector<std::string> about = wrap(menu::texts::text("setting.reflex.about"), 74);
  REQUIRE(about.size() == 3);
  CHECK(about[0] == "The driver starts each frame's game tick as late as the card can take the");
  CHECK(about[1] == "frame, so what the pad does shows sooner. Boost also holds the card at its");
  CHECK(about[2] == "highest clock. NVIDIA cards.");
}

TEST(settings_menu_nearest_sensitivity_step) {
  using menu::detail::nearest_sens_idx;
  CHECK(nearest_sens_idx(1.0f) == 4);
  CHECK(nearest_sens_idx(0.0f) == 0);
  CHECK(nearest_sens_idx(100.0f) == 11);
  CHECK(nearest_sens_idx(0.6f) == 2);
  // Halfway between two steps: the first.
  CHECK(nearest_sens_idx(1.125f) == 4);
}

// menu.rs release_tests.
TEST(settings_menu_keys_still_down_after_the_dialog_keep_the_menu_waiting) {
  using namespace menu::detail;
  const Instant t0 = Instant{} + std::chrono::hours(1);
  const Instant until = t0 + DIALOG_RELEASE;
  const Instant later = t0 + DIALOG_RELEASE * 2;
  CHECK(release_step(until, later, true) == std::optional<Instant>(later + DIALOG_RELEASE));
  CHECK(release_step(until, t0 + milliseconds(10), false) == std::optional<Instant>(until));
  CHECK(release_step(until, until, false) == std::nullopt);
  CHECK(release_step_bounded(t0, until, t0 + SWALLOW_MAX - milliseconds(50), true) ==
        std::optional<Instant>(t0 + SWALLOW_MAX));
  CHECK(release_step_bounded(t0, until, t0 + SWALLOW_MAX, true) == std::nullopt);
}

// menu.rs swallow_tests.
TEST(settings_menu_post_close_step_clears_swallow_on_release_and_reports_expiry_when_stuck) {
  using namespace menu::detail;
  const Instant t0 = Instant{} + std::chrono::hours(1);
  const u8 f10[] = {0x79};
  const u8 w[] = {'W'};
  std::optional<Swallow> sw = Swallow::start(menu::TOGGLE, 0x3, f10, t0);
  CHECK((post_close_step(sw, menu::TOGGLE, 0x3, f10, t0 + milliseconds(50)) == PostClose{true, false}));
  CHECK(sw.has_value());
  CHECK((post_close_step(sw, 0, 0, {}, t0 + milliseconds(80)) == PostClose{false, false}));
  CHECK(!sw.has_value());
  CHECK((post_close_step(sw, 0, 0, w, t0 + milliseconds(100)) == PostClose{false, false}));
  std::optional<Swallow> stuck = Swallow::start(menu::TOGGLE, 0, f10, t0);
  CHECK((post_close_step(stuck, menu::TOGGLE, 0, f10, t0 + SWALLOW_MAX) == PostClose{false, true}));
  CHECK(!stuck.has_value());
}

TEST(settings_menu_closing_swallow_ignores_unrelated_keys_and_holds_a_chord) {
  using namespace menu::detail;
  const Instant t0 = Instant{} + std::chrono::hours(1);
  const Instant t1 = t0 + milliseconds(20);
  const u8 esc[] = {0x1B};
  const u8 w[] = {'W'};
  const u8 f10[] = {0x79};
  const Swallow sw = Swallow::start(menu::BACK, 0x8, esc, t0);
  CHECK(sw.active(menu::BACK, 0x8, esc, t1));
  CHECK(sw.active(0, 0x8, {}, t1));
  CHECK(sw.active(0, 0, esc, t1));
  CHECK(!sw.active(0, 0, w, t1));
  CHECK(!sw.active(0, 0x4, {}, t1));
  CHECK(!sw.active(0, 0, {}, t1));
  // View + Menu: letting one go keeps the other swallowed.
  constexpr u32 kView = 0x2, kMenu = 0x1;
  const Swallow chord = Swallow::start(menu::TOGGLE, kView | kMenu, {}, t0);
  CHECK(chord.active(0, kMenu, {}, t1));
  CHECK(!chord.active(0, 0, {}, t1));
  const Instant at_1s = t0 + milliseconds(1000);
  CHECK(chord.active(menu::TOGGLE, kView | kMenu, {}, at_1s));
  CHECK(chord.active(0, kView, {}, at_1s));
  CHECK(!chord.active(0, 0, {}, at_1s + milliseconds(50)));
  CHECK(!chord.active(menu::TOGGLE, kView | kMenu, {}, t0 + SWALLOW_MAX));
  // Upstream 9b634899 (#3646): the stick held the same way on both sides of
  // closing does not extend the block once the digital closer is let go; a
  // D-pad or arrow-key Left still blocks until it releases.
  constexpr u32 kB = 0x8, kDpadLeft = 0x100;  // gameinput::B, gameinput::LEFT
  const Swallow stick = Swallow::start(menu::BACK | menu::LEFT, kB, {}, t0);
  CHECK(stick.active(menu::BACK | menu::LEFT, kB, {}, t1));
  CHECK(!stick.active(menu::LEFT, 0, {}, t1));
  const Swallow dpad = Swallow::start(menu::LEFT, kDpadLeft, {}, t0);
  CHECK(dpad.active(menu::LEFT, kDpadLeft, {}, t1));
  CHECK(!dpad.active(menu::LEFT, 0, {}, t1));
  const u8 arrow_left[] = {0x25};
  const Swallow arrow = Swallow::start(menu::LEFT, 0, arrow_left, t0);
  CHECK(arrow.active(menu::LEFT, 0, arrow_left, t1));
  CHECK(!arrow.active(menu::LEFT, 0, {}, t1));
  // A stuck key: over at the deadline.
  const Swallow key = Swallow::start(menu::TOGGLE, 0, f10, t0);
  CHECK(key.active(menu::TOGGLE, 0, f10, t0 + milliseconds(1000)));
  CHECK(!key.active(menu::TOGGLE, 0, f10, t0 + SWALLOW_MAX));
}

TEST(settings_menu_without_settings_takes_no_input) {
  settings::detail::reset_for_test();
  menu::detail::reset_for_test();
  const u8 f10[] = {0x79};
  CHECK(!menu::detail::input_at(menu::TOGGLE, 0, f10, Instant{} + std::chrono::hours(1)));
  CHECK(!menu::is_open());
  CHECK(!hle::pending::settings::is_open());
}

TEST(settings_menu_f10_opens_the_classic_panel_on_the_picture_page) {
  Loaded m("[picture]\nreflex = boost\n");
  CHECK(!menu::is_open());
  CHECK(m.press(menu::TOGGLE, {0x79}));
  CHECK(menu::is_open() && hle::pending::settings::is_open());
  CHECK(g_shows == 1);
  REQUIRE(g_panel.has_value());
  const Panel& p = *g_panel;
  CHECK(menu::detail::shown_for_test() == g_panel);
  CHECK(p.columns == 76);
  REQUIRE(p.rows.size() == kRows);
  // The title and its three tabs, the page's first.
  CHECK(p.rows[0].band == Band::Title);
  CHECK((p.rows[0].spans == std::vector<Span>{{1, "Settings", Tone::Heading},
                                              {39, "[Picture]", Tone::Value},
                                              {50, " Controls ", Tone::Dim},
                                              {62, " Untested ", Tone::Dim}}));
  const auto list = picture();
  CHECK((p.rows[1].spans == std::vector<Span>{{1, "Read in the title's code.", Tone::Dim},
                                              {66, std::format("1/{}", list.size() + 3), Tone::Dim}}));
  CHECK(p.rows[2].band == Band::Rule && p.rows[2].spans.empty());
  // The first fourteen options of the page, the cursor on the first.
  for (usize i = 0; i < 14; ++i) {
    const Row& r = p.rows[kFirstOption + i];
    CHECK(r.band == (i == 0 ? Band::Selected : Band::Plain));
    // An option the catalogue has no label for (the AMD flavor's own) shows the table's.
    const std::string label(menu::texts::lookup(std::string("setting.") + std::string(list[i]->key) + ".label")
                                .value_or(list[i]->label));
    CHECK(text_at(r, 2) == label);
    CHECK(span_at(r, 2) != nullptr && span_at(r, 2)->tone == (i == 0 ? Tone::Heading : Tone::Text));
  }
  CHECK(text_at(p.rows[kFirstOption], 2) == "Language");
  CHECK(text_at(p.rows[kFirstOption], 34) == "default (auto)");
  CHECK(p.rows[17].band == Band::Rule);
  CHECK(text_at(p.rows[kAbout], 1) ==
        "Display language for the menu, performance overlay and advisor. Takes");
  CHECK(text_at(p.rows[kAbout + 1], 1) == "effect immediately.");
  CHECK((p.rows[kEffect].spans == std::vector<Span>{{1, "Takes effect at once.", Tone::Now}}));
  CHECK((p.rows[kEffect + 1].spans == std::vector<Span>{{1, "", Tone::Now}}));
  CHECK(p.rows[23].band == Band::Rule);
  CHECK((p.rows[kHints].spans == std::vector<Span>{{1,
                                                    "Up/Down move   Left/Right page   A/Enter change   B/Esc close   "
                                                    "F10 hide",
                                                    Tone::Dim}}));
  // The file's value of an option of the layer's, and when it takes effect.
  const usize reflex = picture_index("reflex");
  REQUIRE(reflex < 14);
  const Row& r = p.rows[kFirstOption + reflex];
  CHECK((r.spans == std::vector<Span>{{2, "NVIDIA Reflex", Tone::Text}, {34, "boost", Tone::Value}, {60, "now", Tone::Now}}));
  // The resolution waits for the next start; a field of the title's does
  // too while its settings manager is not hooked.
  CHECK(text_at(p.rows[kFirstOption + picture_index("resolution")], 60) == "next start");
  CHECK(text_at(p.rows[kFirstOption + picture_index("frame_rate")], 34) == "title");
  CHECK(text_at(p.rows[kFirstOption + picture_index("frame_rate")], 60) == "next start");
  // The upscaler changes at once only where the layer's upscaler is live.
  CHECK(text_at(p.rows[kFirstOption + picture_index("upscaler")], 34) == "default (DLSS where the card has it, else FSR)");
  CHECK(span_at(p.rows[kFirstOption + picture_index("upscaler")], 60) == nullptr);
  CHECK(text_at(p.rows[kFirstOption + picture_index("upscaler_mode")], 34) == "default (performance)");
  CHECK(text_at(p.rows[kFirstOption + picture_index("upscaler_mode")], 60) == "next start");
}

TEST(settings_menu_cursor_moves_wraps_scrolls_and_repeats) {
  Loaded m("");
  const usize count = picture().size() + 3;
  (void)m.press(menu::TOGGLE);
  (void)m.press(menu::DOWN);
  REQUIRE(g_panel.has_value());
  CHECK(text_at(g_panel->rows[1], 66) == std::format("2/{}", count));
  CHECK(g_panel->rows[kFirstOption + 1].band == Band::Selected);
  // Up from the first row: the last, the import, with the list scrolled.
  (void)m.press(menu::UP);
  (void)m.press(menu::UP);
  CHECK(text_at(g_panel->rows[1], 66) == std::format("{0}/{0}", count));
  const Row* last = selected_row(*g_panel);
  REQUIRE(last != nullptr);
  CHECK(last == &g_panel->rows[kFirstOption + 13]);
  CHECK((last->spans == std::vector<Span>{{2, "Import settings", Tone::Heading},
                                          {34, "Choose file...", Tone::Value},
                                          {60, "now", Tone::Now}}));
  CHECK(text_at(g_panel->rows[kFirstOption + 12], 2) == "Export settings");
  CHECK(text_at(g_panel->rows[kFirstOption + 12], 34) == "Export now");
  CHECK(text_at(g_panel->rows[kFirstOption + 11], 2) == "Menu style");
  CHECK(text_at(g_panel->rows[kFirstOption + 11], 34) == "classic");
  CHECK(text_at(g_panel->rows[kAbout], 1) ==
        "Reads an exported .ini chosen in the Windows dialog and applies it.");
  // The three rows answer with a note, and write nothing.
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(g_panel->rows[kStatus], 1) == "The settings import is not in LarpCity Neo yet.");
  (void)m.press(menu::UP);
  CHECK(text_at(g_panel->rows[kStatus], 1).empty());
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(g_panel->rows[kStatus], 1) == "The settings export is not in LarpCity Neo yet.");
  (void)m.press(menu::UP);
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(g_panel->rows[kStatus], 1) ==
        "The new look is not in LarpCity Neo yet: the classic panel is the menu.");
  CHECK(!std::filesystem::exists(m.dir.path / "menu_style.ini"));
  // Down from the last row: the first, the list back at its top.
  (void)m.press(menu::DOWN);
  (void)m.press(menu::DOWN);
  (void)m.press(menu::DOWN);
  CHECK(text_at(g_panel->rows[1], 66) == std::format("1/{}", count));
  CHECK(g_panel->rows[kFirstOption].band == Band::Selected);
  // A direction held: once at the press, again after 350 ms, then every 90.
  const Instant t0 = m.now + milliseconds(100);
  const auto at = [&](milliseconds after) {
    (void)menu::detail::input_at(menu::DOWN, 0, {}, t0 + after);
    return text_at(g_panel->rows[1], 66);
  };
  CHECK(at(milliseconds(0)) == std::format("2/{}", count));
  CHECK(at(milliseconds(349)) == std::format("2/{}", count));
  CHECK(at(milliseconds(350)) == std::format("3/{}", count));
  CHECK(at(milliseconds(439)) == std::format("3/{}", count));
  CHECK(at(milliseconds(440)) == std::format("4/{}", count));
  // Let go, the repeat is over; a later press counts once.
  (void)menu::detail::input_at(0, 0, {}, t0 + milliseconds(450));
  (void)menu::detail::input_at(0, 0, {}, t0 + milliseconds(2000));
  CHECK(text_at(g_panel->rows[1], 66) == std::format("4/{}", count));
}

TEST(settings_menu_a_change_is_written_to_the_file_and_given_to_the_layer) {
  Loaded m("; a comment\n[picture]\nreflex = default ; the layer's\n[untested]\n");
  (void)m.press(menu::TOGGLE);
  m.presses(menu::DOWN, picture_index("reflex"));
  REQUIRE(g_panel.has_value());
  const Row* r = selected_row(*g_panel);
  REQUIRE(r != nullptr);
  CHECK((r->spans == std::vector<Span>{{2, "NVIDIA Reflex", Tone::Heading}, {34, "default (on)", Tone::Value}, {60, "now", Tone::Now}}));
  // With nothing to say of its own, the status line is the layer's.
  CHECK((g_panel->rows[kStatus].spans == std::vector<Span>{{1, "Reflex: a status line", Tone::Later}}));
  // A/Enter: the value is being chosen, from the file's (the default first).
  (void)m.press(menu::CONFIRM);
  r = selected_row(*g_panel);
  CHECK(text_at(*r, 34) == "< default (on) >");
  CHECK(text_at(g_panel->rows[kHints], 1) == "Left/Right choose   A/Enter set   B/Esc cancel");
  // Its picks: the default, off, on, boost, and round again.
  const char* const forward[] = {"< off >", "< on >", "< boost >", "< default (on) >", "< off >"};
  for (const char* const want : forward) {
    (void)m.press(menu::RIGHT);
    CHECK(text_at(*selected_row(*g_panel), 34) == want);
  }
  (void)m.press(menu::LEFT);
  (void)m.press(menu::UP);
  CHECK(text_at(*selected_row(*g_panel), 34) == "< boost >");
  // The cursor did not move, and nothing was changed yet.
  CHECK(text_at(*selected_row(*g_panel), 2) == "NVIDIA Reflex");
  CHECK(g_reflex.empty());
  CHECK(read(m.path) == "; a comment\n[picture]\nreflex = default ; the layer's\n[untested]\n");
  // B/Esc: not changed.
  (void)m.press(menu::BACK);
  CHECK(menu::is_open());
  CHECK(text_at(*selected_row(*g_panel), 34) == "default (on)");
  CHECK(g_reflex.empty());
  // Chosen again and set: its line in the file replaced, the comment kept,
  // and the layer told at once.
  (void)m.press(menu::CONFIRM);
  m.presses(menu::DOWN, 3);
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(*selected_row(*g_panel), 34) == "boost");
  CHECK(text_at(g_panel->rows[kHints], 1).starts_with("Up/Down move"));
  CHECK(read(m.path) == "; a comment\n[picture]\nreflex = boost ; the layer's\n[untested]\n");
  CHECK(g_reflex == std::vector<u8>{2});
  // The same value again writes and tells nothing.
  (void)m.press(menu::CONFIRM);
  m.presses(menu::RIGHT, 0);
  (void)m.press(menu::CONFIRM);
  CHECK(g_reflex == std::vector<u8>{2});
  // Back to the default: the line says so, the layer gets its own default.
  (void)m.press(menu::CONFIRM);
  (void)m.press(menu::RIGHT);
  (void)m.press(menu::CONFIRM);
  CHECK(read(m.path) == "; a comment\n[picture]\nreflex = default ; the layer's\n[untested]\n");
  CHECK((g_reflex == std::vector<u8>{2, 1}));
  // What a new start reads is what the menu wrote.
  (void)m.press(menu::CONFIRM);
  (void)m.press(menu::RIGHT);
  (void)m.press(menu::CONFIRM);
  CHECK(read(m.path) == "; a comment\n[picture]\nreflex = off ; the layer's\n[untested]\n");
  g_reflex.clear();
  settings::detail::reset_for_test();
  settings::load(m.path);
  CHECK(g_reflex == std::vector<u8>{0});
}

TEST(settings_menu_an_option_of_the_title_waits_for_the_start_without_its_hooks) {
  Loaded m("");
  (void)m.press(menu::TOGGLE);
  m.presses(menu::DOWN, picture_index("frame_rate"));
  REQUIRE(g_panel.has_value());
  CHECK((selected_row(*g_panel)->spans ==
         std::vector<Span>{{2, "Frame-rate cap", Tone::Heading}, {34, "title", Tone::Value}, {60, "next start", Tone::Later}}));
  CHECK((g_panel->rows[kEffect].spans ==
         std::vector<Span>{{1, "Takes effect at the next start (no hook of the condition of the settings", Tone::Later}}));
  CHECK(text_at(g_panel->rows[kEffect + 1], 1) == "manager's update).");
  // No settings manager was found in the title: said in the status line.
  CHECK((g_panel->rows[kStatus].spans ==
         std::vector<Span>{{1, "No hooks for this build: the title's settings are not changed.", Tone::Fixed}}));
  // Its picks: the title's own, 30, 40, 60.
  (void)m.press(menu::CONFIRM);
  m.presses(menu::RIGHT, 3);
  CHECK(text_at(*selected_row(*g_panel), 34) == "< 60 >");
  (void)m.press(menu::CONFIRM);
  CHECK(read(m.path).find("frame_rate = 60\n") != std::string::npos);
  CHECK(text_at(*selected_row(*g_panel), 34) == "60");
  // With the manager hooked and its update's condition watched, it is at once.
  static const game::hooks::SettingsManager manager{};
  settings::hooked(manager, true);
  (void)m.press(menu::DOWN);
  (void)m.press(menu::UP);
  CHECK(text_at(*selected_row(*g_panel), 60) == "now");
  CHECK((g_panel->rows[kEffect].spans == std::vector<Span>{{1, "Takes effect at once.", Tone::Now}}));
  CHECK(text_at(g_panel->rows[kStatus], 1).empty());
  // The resolution still waits, and says what this run has.
  m.presses(menu::UP, picture_index("frame_rate") - picture_index("resolution"));
  CHECK(text_at(*selected_row(*g_panel), 2) == "Resolution");
  (void)m.press(menu::CONFIRM);
  (void)m.press(menu::RIGHT);
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(*selected_row(*g_panel), 60) == "next start");
  CHECK(text_at(g_panel->rows[kEffect], 1) ==
        "Takes effect at the next start (the title makes its window and back");
  CHECK((g_panel->rows[kStatus].spans == std::vector<Span>{{1, "This run: title.", Tone::Later}}));
  // The upscaler's mode is at once where the layer's upscaler is live.
  g_upscaler_live = true;
  m.presses(menu::DOWN, picture_index("upscaler_mode") - picture_index("resolution"));
  CHECK(text_at(*selected_row(*g_panel), 2) == "Upscaler mode");
  CHECK(text_at(*selected_row(*g_panel), 60) == "now, resets");
}

TEST(settings_menu_an_option_fixed_by_the_environment_is_not_changed) {
  clear_settings_env();
  Loaded m("[picture]\nreflex = off\n");
  // `Loaded` cleared the environment before its load: load again with it.
  _putenv_s("LARP_REFLEX", "boost");
  settings::detail::reset_for_test();
  settings::load(m.path);
  menu::detail::reset_for_test();
  (void)m.press(menu::TOGGLE);
  m.presses(menu::DOWN, picture_index("reflex"));
  REQUIRE(g_panel.has_value());
  CHECK((selected_row(*g_panel)->spans == std::vector<Span>{{2, "NVIDIA Reflex", Tone::Heading},
                                                            {34, "boost", Tone::Fixed},
                                                            {60, "environment", Tone::Fixed}}));
  CHECK((g_panel->rows[kEffect].spans ==
         std::vector<Span>{{1, "Fixed by LARP_REFLEX=boost in the environment; the file's value is not", Tone::Fixed}}));
  CHECK((g_panel->rows[kEffect + 1].spans == std::vector<Span>{{1, "used.", Tone::Fixed}}));
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(g_panel->rows[kStatus], 1) == "Fixed by LARP_REFLEX in the environment: not changed here.");
  CHECK(text_at(*selected_row(*g_panel), 34) == "boost");
  CHECK(read(m.path) == "[picture]\nreflex = off\n");
  _putenv_s("LARP_REFLEX", "");
}

TEST(settings_menu_pages_and_the_controls_tab) {
  hle::gameinput::controls::Controls c;
  c.profile = hle::gameinput::controls::Profile::Custom;
  c.sensitivity = 1.5f;
  c.invert_y = true;
  hle::gameinput::mouse::detail::reset_for_test(c);
  Loaded m("");
  (void)m.press(menu::TOGGLE);
  // Tab, Page Down, E and the right shoulder: the next page; Left and Right too.
  (void)m.press(menu::NEXT_PAGE);
  REQUIRE(g_panel.has_value() && g_panel->rows.size() == kRows);
  CHECK((g_panel->rows[0].spans == std::vector<Span>{{1, "Settings", Tone::Heading},
                                                     {39, " Picture ", Tone::Dim},
                                                     {50, "[Controls]", Tone::Value},
                                                     {62, " Untested ", Tone::Dim}}));
  CHECK(text_at(g_panel->rows[1], 66) == "1/7");
  CHECK((g_panel->rows[kFirstOption].spans == std::vector<Span>{{2, "Controls profile", Tone::Heading},
                                                                {34, "Custom", Tone::Value},
                                                                {60, "controls.ini", Tone::Later}}));
  CHECK(text_at(g_panel->rows[kFirstOption + 2], 2) == "Mouse sensitivity");
  CHECK(text_at(g_panel->rows[kFirstOption + 2], 34) == "1.50");
  CHECK(text_at(g_panel->rows[kFirstOption + 3], 34) == "on");
  CHECK(text_at(g_panel->rows[kFirstOption + 6], 2) == "Keyboard driving");
  CHECK(g_panel->rows[kFirstOption + 7].spans.empty());
  // It changes nothing, and says so.
  (void)m.press(menu::DOWN);
  CHECK(g_panel->rows[kFirstOption + 1].band == Band::Selected);
  (void)m.press(menu::CONFIRM);
  CHECK(text_at(g_panel->rows[kStatus], 1) ==
        "Not changed here in LarpCity Neo yet: edit controls.ini and start the game again.");
  (void)m.press(menu::RIGHT);
  CHECK(text_at(g_panel->rows[0], 62) == "[Untested]");
  CHECK(text_at(g_panel->rows[1], 1) == "Read by the title; their effect on this host is not known.");
  usize untested = 0;
  for (const gs::Setting& s : gs::SETTINGS)
    if (s.page == gs::Page::Untested) ++untested;
  CHECK(text_at(g_panel->rows[1], 66) == std::format("1/{}", untested));
  (void)m.press(menu::NEXT_PAGE);
  CHECK(text_at(g_panel->rows[0], 39) == "[Picture]");
  (void)m.press(menu::PREV_PAGE);
  CHECK(text_at(g_panel->rows[0], 62) == "[Untested]");
  (void)m.press(menu::LEFT);
  CHECK(text_at(g_panel->rows[0], 50) == "[Controls]");
  // Each page keeps its cursor.
  CHECK(text_at(g_panel->rows[1], 66) == "2/7");
}

TEST(settings_menu_close_keeps_what_was_held_from_the_title_until_let_go) {
  Loaded m("");
  const u8 f10[] = {0x79};
  const u8 esc[] = {0x1B};
  const u8 w[] = {'W'};
  Instant t = m.now;
  const auto poll = [&](u32 held, std::span<const u8> vks, u32 pad = 0) {
    t += milliseconds(8);
    return menu::detail::input_at(held, pad, vks, t);
  };
  // Closed: the title has the input.
  CHECK(!poll(0, w));
  // F10 down opens it; held on, it does not close it again.
  CHECK(poll(menu::TOGGLE, f10));
  CHECK(poll(menu::TOGGLE, f10));
  CHECK(menu::is_open() && g_shows == 1);
  // Open: the title gets nothing, whatever is held.
  CHECK(poll(0, w));
  // Esc closes it; while Esc is still down the title gets nothing, then all.
  CHECK(poll(menu::BACK, esc));
  CHECK(!menu::is_open() && g_hides == 1 && !g_panel.has_value());
  CHECK(!menu::detail::shown_for_test().has_value());
  CHECK(poll(menu::BACK, esc));
  CHECK(poll(0, esc));
  CHECK(!poll(0, w));
  CHECK(!poll(0, esc));
  // F10 again: open, and closed by F10, with the same hold on F10.
  CHECK(poll(menu::TOGGLE, f10));
  CHECK(poll(0, {}));
  CHECK(poll(menu::TOGGLE, f10));
  CHECK(!menu::is_open() && g_hides == 2);
  CHECK(poll(menu::TOGGLE, f10));
  // A key stuck down gives the input back after two seconds.
  t += milliseconds(2000);
  CHECK(!poll(menu::TOGGLE, f10));
  // The pad's chord is held back by its buttons.
  CHECK(!poll(0, {}));
  CHECK(poll(menu::TOGGLE, {}, 0x3));
  CHECK(poll(0, {}, 0x3));
  CHECK(poll(menu::TOGGLE, {}, 0x3));
  CHECK(!menu::is_open());
  CHECK(poll(0, {}, 0x1));
  CHECK(!poll(0, {}, 0));
}

TEST(settings_menu_f7_switches_the_first_person_view_and_keeps_it_in_the_file) {
  Loaded m("[picture]\n");
  const u8 f7[] = {0x76};
  // Menu closed: F7 changes the option and the title keeps the input.
  CHECK(!menu::detail::input_at(menu::FIRST_PERSON, 0, f7, m.now));
  CHECK(g_first_person);
  CHECK(read(m.path) == "[picture]\nfirst_person = on\n");
  // Held on: nothing more.
  CHECK(!menu::detail::input_at(menu::FIRST_PERSON, 0, f7, m.now + milliseconds(8)));
  CHECK(g_first_person);
  (void)menu::detail::input_at(0, 0, {}, m.now + milliseconds(16));
  CHECK(!menu::detail::input_at(menu::FIRST_PERSON, 0, f7, m.now + milliseconds(24)));
  CHECK(!g_first_person);
  CHECK(read(m.path) == "[picture]\nfirst_person = off\n");
  // A start with the file's value on turns the view on.
  write(m.path, "[picture]\nfirst_person = on\n");
  settings::detail::reset_for_test();
  settings::load(m.path);
  CHECK(g_first_person);
}

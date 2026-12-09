// The settings menu over the game: port of larp-hle settings/menu.rs at
// 06c7b857 (the classic panel). A part of settings_win.cpp, included at its
// end inside `larp::hle::settings`: the menu works on the settings' state
// (`State`, `Opt`, `ours`, `save`), which that file keeps to itself.
//
// As the Rust: the Picture and Untested tabs list the options of the table
// by page; a change is written to the settings file at once and given to
// the layer or queued for the title's settings manager, or waits for the
// next start, as `Opt`'s `when` says.
//
// Differences from the Rust, each said in the panel:
// - The Controls tab shows `controls.ini`'s options as they are read and
//   changes nothing (gameinput/controls.h: writing that file is not ported,
//   nor the key rebinding).
// - The menu style, export and import rows are there and answer with a
//   note (settings/look.rs and settings/share.rs are not ported). The
//   menu's own file (`menu_style.ini`) is not written; a `style = new` in
//   it shows the classic panel.
// - The texts are English (settings_menu.h).

namespace menu {

namespace {

using detail::Instant;
using detail::Swallow;
using game::settings::Page;
using game::settings::When;

constexpr u32 DIRECTIONS = UP | DOWN | LEFT | RIGHT;

constexpr u16 COLUMNS = 76;
// Options shown at once; the list scrolls past them.
constexpr usize VISIBLE = 14;
constexpr u16 LABEL_AT = 2;
constexpr u16 VALUE_AT = 34;
constexpr u16 WHEN_AT = 60;
// Rows of the selected option's description.
constexpr usize ABOUT_ROWS = 2;
// Rows of when its change takes effect.
constexpr usize EFFECT_ROWS = 2;

// The menu's style as a row of the classic panel (not one of the options),
// and the settings export and import after it.
constexpr usize STYLE_ROW = static_cast<usize>(-1);
constexpr usize EXPORT_ROW = static_cast<usize>(-1) - 1;
constexpr usize IMPORT_ROW = static_cast<usize>(-1) - 2;

// The file the released build's export writes beside the settings file.
constexpr std::string_view kExportFileName = "larp-settings-export.ini";

constexpr std::string_view kNoNewLook = "The new look is not in LarpCity Neo yet: the classic panel is the menu.";
constexpr std::string_view kNoExport = "The settings export is not in LarpCity Neo yet.";
constexpr std::string_view kNoImport = "The settings import is not in LarpCity Neo yet.";
constexpr std::string_view kControlsReadOnly =
    "Not changed here in LarpCity Neo yet: edit controls.ini and start the game again.";

std::atomic<bool> g_menu_open{false};

// The panel last shown, for the unit tests.
std::mutex g_shown_mu;
std::optional<Panel> g_shown;

void show_panel(Panel panel) {
  if (host().show) host().show(panel);
  const std::lock_guard lock(g_shown_mu);
  g_shown = std::move(panel);
}

void hide_panel() {
  if (host().hide) host().hide();
  const std::lock_guard lock(g_shown_mu);
  g_shown.reset();
}

// Whether a row of a page is one of the three and no option.
constexpr bool special(usize o) noexcept { return o >= IMPORT_ROW; }

// Where `pick` stands in an option's picks: the default first.
constexpr usize index_of(Pick pick) noexcept { return pick ? *pick + 1 : 0; }
constexpr Pick pick_of(usize index) noexcept { return index == 0 ? Pick{} : Pick{index - 1}; }

// When a change of `o` takes effect in this run (settings.rs `Opt::when`).
// One of the layer's own options does not go through the title's settings
// manager. The virtual HUD's case is not here: this build has none.
When when_of(const Opt& o, bool live) {
  const When w = o.def->when;
  const bool now_or_reset = w.tag == When::Tag::Now || w.tag == When::Tag::Reset;
  if (now_or_reset && !live && o.def->target.in_block())
    return When::start("no hook of the condition of the settings manager's update");
  if (w.tag == When::Tag::Reset && (o.def->target.tag == Tag::Upscaler || o.def->target.tag == Tag::UpscalerScale) &&
      !(host().upscaler_live && host().upscaler_live()))
    return When::start("neither DLSS nor FSR is there, or no hook of the title's frame reset");
  return w;
}

// A language's own name by its tag (the locales' `name`).
std::optional<std::string_view> language_name(std::string_view tag) noexcept {
  static constexpr std::pair<std::string_view, std::string_view> kNames[] = {
      {"en", "English"},
      {"de", "Deutsch"},
      {"fr", "Fran\303\247ais"},
      {"pl", "Polski"},
      {"tr", "T\303\274rk\303\247""e"},
      {"zh-CN", "\347\256\200\344\275\223\344\270\255\346\226\207"},
      {"zh-TW", "\347\271\201\351\253\224\344\270\255\346\226\207"},
      {"es", "Espa\303\261ol"},
      {"pt-BR", "Portugu\303\252s (Brasil)"},
      {"ru", "\320\240\321\203\321\201\321\201\320\272\320\270\320\271"},
      {"it", "Italiano"},
  };
  for (const auto& [t, name] : kNames)
    if (same_text(t, tag)) return name;
  return std::nullopt;
}

// A choice's text as the panel shows it (settings.rs `display_choice`).
std::string display_choice(const Target& target, std::string_view text) {
  if (target.tag == Tag::Language) return std::string(language_name(text).value_or(text));
  static constexpr std::pair<std::string_view, std::string_view> kKeys[] = {
      {"off", "menu.choice.off"},
      {"on", "menu.choice.on"},
      {"low", "menu.choice.low"},
      {"medium", "menu.choice.medium"},
      {"high", "menu.choice.high"},
      {"ultra", "menu.choice.ultra"},
      {"native", "menu.choice.native"},
      {"ultra quality", "menu.choice.ultra_quality"},
      {"quality", "menu.choice.quality"},
      {"balanced", "menu.choice.balanced"},
      {"performance", "menu.choice.performance"},
      {"ultra performance", "menu.choice.ultra_performance"},
      {"boost", "menu.choice.boost"},
      {"full", "menu.choice.full"},
      {"1 level down", "menu.choice.1_level_down"},
      {"2 levels down", "menu.choice.2_levels_down"},
      {"auto", "menu.choice.auto"},
  };
  for (const auto& [t, key] : kKeys)
    if (t == text) return std::string(texts::text(key));
  return std::string(text);
}

// An option's value as the panel shows it (settings.rs `Opt::display_text`).
std::string display_text(const Opt& o, Pick pick) {
  if (pick) return display_choice(o.def->target, o.def->choices[*pick].text);
  if (const auto ours_default = o.def->target.layer_default()) {
    const std::string label = o.def->target.tag == Tag::Upscaler || o.def->target.tag == Tag::FrameGenerator
                                  ? std::string(texts::text("menu.default.dlss_or_fsr"))
                                  : display_choice(o.def->target, *ours_default);
    return std::format("{} ({})", texts::text("menu.value.default"), label);
  }
  const std::string_view title_word = texts::text("menu.value.title");
  if (o.title) return std::format("{} ({})", title_word, o.number(*o.title));
  return std::string(title_word);
}

// How one of the layer's own options stands: a line for the menu, empty
// with nothing to say (settings.rs `ours_status`).
std::string ours_status(const Target& target) {
  if (target.tag == Tag::Menyoo) {
    return GetModuleHandleW(L"MenyooDX12.dll") ? "Loaded in this session" : "Inactive in this session";
  }
  if (target.in_block() || !host().status) return {};
  return host().status(target.tag);
}

// When a change takes effect, as the panel says it (file.rs `when_localized`).
std::string when_localized(const When& w) {
  switch (w.tag) {
    case When::Tag::Now: return std::string(texts::text("menu.effect.now"));
    case When::Tag::Reset: return std::string(texts::text("menu.effect.reset"));
    case When::Tag::Start: break;
  }
  std::string_view why = w.reason;
  if (why == "the title makes its window and back buffers at this size once, at start")
    why = texts::text("setting.start_reason.resolution");
  else if (why == "no hook of the condition of the settings manager's update")
    why = texts::text("setting.start_reason.no_update_hook");
  else if (why == "neither DLSS nor FSR is there, or no hook of the title's frame reset")
    why = texts::text("setting.start_reason.no_upscaler_or_reset");
  const std::string_view args[] = {why};
  return texts::format("menu.effect.start", args);
}

std::pair<std::string_view, Tone> when_text(const When& w) {
  switch (w.tag) {
    case When::Tag::Now: return {texts::text("menu.when.now"), Tone::Now};
    case When::Tag::Reset: return {texts::text("menu.when.reset"), Tone::Now};
    case When::Tag::Start: break;
  }
  return {texts::text("menu.when.start"), Tone::Later};
}

std::string_view setting_label(const Setting& def) {
  return texts::lookup(std::format("setting.{}.label", def.key)).value_or(def.label);
}

std::string_view setting_about(const Setting& def) {
  return texts::lookup(std::format("setting.{}.about", def.key)).value_or(def.about);
}

// The options of a settings page (TAB_PICTURE or TAB_UNTESTED), by index.
std::vector<usize> on_page(const State& s, usize page) {
  std::vector<usize> list;
  if (page != TAB_PICTURE && page != TAB_UNTESTED) return list;
  const Page target = page == TAB_PICTURE ? Page::Picture : Page::Untested;
  for (usize i = 0; i < s.opts.size(); ++i)
    if (s.opts[i].def->page == target) list.push_back(i);
  // The first page ends with the menu's style and the export and import of
  // the settings.
  if (page == TAB_PICTURE) list.insert(list.end(), {STYLE_ROW, EXPORT_ROW, IMPORT_ROW});
  return list;
}

// The Controls tab's rows: `controls.ini`'s options (menu.rs `ControlRow`,
// without the bindings and the reset).
enum class ControlRow : u8 {
  Profile,
  Enabled,
  Sensitivity,
  InvertY,
  WheelInvert,
  VehicleAutoCenter,
  KeyboardDriving,
};
constexpr ControlRow kControlRows[] = {
    ControlRow::Profile,     ControlRow::Enabled,           ControlRow::Sensitivity,     ControlRow::InvertY,
    ControlRow::WheelInvert, ControlRow::VehicleAutoCenter, ControlRow::KeyboardDriving,
};

struct ControlInfo {
  std::string_view label;
  std::string value;
  std::string_view about;
};

// A row's label, its value as the file gave it and what it is
// (menu.rs `control_row_info`).
ControlInfo control_row_info(ControlRow which) {
  namespace mouse = gameinput::mouse;
  const auto on_off = [](bool v) { return std::string(v ? "on" : "off"); };
  switch (which) {
    case ControlRow::Profile: {
      const gameinput::controls::Controls* const c = gameinput::controls::active();
      std::string_view label = "Custom";
      if (c->profile == gameinput::controls::Profile::Modern) label = "Modern PC";
      if (c->profile == gameinput::controls::Profile::Classic) label = "Classic PC (default)";
      return {"Controls profile", std::string(label),
              "Classic PC is the default. Shift runs, Ctrl crouches, and middle click switches panels while Tab is "
              "held. Picking a preset replaces every binding."};
    }
    case ControlRow::Enabled:
      return {"Mouse & keyboard", on_off(mouse::live_enabled()),
              "Enable PC mouse & keyboard input (controllers still work; LARP_CONTROLS=pad locks off)."};
    case ControlRow::Sensitivity:
      return {"Mouse sensitivity", std::format("{:.2f}", mouse::look_sensitivity()),
              "Mouse look speed multiplier (works for both stick and direct camera; [ and ] adjust live)."};
    case ControlRow::InvertY:
      return {"Invert mouse Y", on_off(mouse::look_invert_y()), "Invert vertical mouse camera look."};
    case ControlRow::WheelInvert:
      return {"Invert wheel scroll", on_off(mouse::wheel_invert()),
              "Reverse scroll wheel direction for weapon/radio cycling."};
    case ControlRow::VehicleAutoCenter: {
      std::string value = "on";
      if (mouse::vehicle_auto_center_mode() == vehicle::AutoCenterMode::Off) value = "off";
      if (mouse::vehicle_auto_center_mode() == vehicle::AutoCenterMode::Auto) value = "auto (1.5s)";
      return {"Vehicle auto-center", std::move(value),
              "Vehicle camera auto-center: on (stock), auto (1.5s mouse hold), or off (F8 cycles live when hooked)."};
    }
    case ControlRow::KeyboardDriving: break;
  }
  return {texts::text("controls.keyboard_driving.label"),
          std::string(texts::text(mouse::keyboard_driving_wanted() ? "menu.choice.on" : "menu.choice.off")),
          texts::text("controls.about.keyboard_driving")};
}

Span span(u16 column, std::string_view text, Tone tone) { return Span{column, std::string(text), tone}; }
Row row(Band band, std::vector<Span> spans = {}) { return Row{band, std::move(spans)}; }
Row rule() { return row(Band::Rule); }

Row title_row(usize page) {
  std::vector<Span> title{span(1, texts::text("menu.title"), Tone::Heading)};
  const std::string_view page_names[PAGE_COUNT] = {
      texts::text("menu.page.picture"),
      texts::lookup("menu.page.controls").value_or("Controls"),
      texts::text("menu.page.untested"),
  };
  u16 tabs_width = 0;
  for (const std::string_view name : page_names)
    tabs_width = static_cast<u16>(tabs_width + texts::display_width(name) + 4);
  u16 column = static_cast<u16>(COLUMNS - 2) > tabs_width ? static_cast<u16>(COLUMNS - 2 - tabs_width) : u16{0};
  for (usize i = 0; i < PAGE_COUNT; ++i) {
    const std::string text = i == page ? std::format("[{}]", page_names[i]) : std::format(" {} ", page_names[i]);
    const u16 width = static_cast<u16>(texts::display_width(text) + 2);
    title.push_back(span(column, text, i == page ? Tone::Value : Tone::Dim));
    column = static_cast<u16>(column + width);
  }
  return row(Band::Title, std::move(title));
}

// `lines` as exactly `count` rows of `tone`, from column 1.
void push_lines(std::vector<Row>& rows, std::vector<std::string> lines, usize count, Tone tone) {
  lines.resize(count);
  for (std::string& line : lines) rows.push_back(row(Band::Plain, {span(1, line, tone)}));
}

void show_controls(const State& s) {
  const usize count = std::size(kControlRows);
  const usize at = std::min(s.menu.cursor[TAB_CONTROLS], count - 1);
  const usize top = s.menu.top[TAB_CONTROLS];
  std::vector<Row> rows;
  rows.push_back(title_row(TAB_CONTROLS));
  rows.push_back(row(Band::Plain, {span(1, "Mouse & Keyboard settings, as controls.ini gave them.", Tone::Dim),
                                   span(WHEN_AT + 6, std::format("{}/{}", at + 1, count), Tone::Dim)}));
  rows.push_back(rule());
  for (usize slot = 0; slot < VISIBLE; ++slot) {
    if (top + slot >= count) {
      rows.push_back(row(Band::Plain));
      continue;
    }
    const bool selected = top + slot == at;
    const ControlInfo info = control_row_info(kControlRows[top + slot]);
    rows.push_back(row(selected ? Band::Selected : Band::Plain,
                       {span(LABEL_AT, info.label, selected ? Tone::Heading : Tone::Text),
                        span(VALUE_AT, info.value, Tone::Value), span(WHEN_AT, "controls.ini", Tone::Later)}));
  }
  rows.push_back(rule());
  push_lines(rows, detail::wrap(control_row_info(kControlRows[at]).about, COLUMNS - 2), ABOUT_ROWS, Tone::Text);
  push_lines(rows, detail::wrap(kControlsReadOnly, COLUMNS - 2), EFFECT_ROWS, Tone::Later);
  rows.push_back(row(Band::Plain, {span(1, s.menu.note.value_or(std::string()), Tone::Later)}));
  rows.push_back(rule());
  rows.push_back(row(Band::Plain, {span(1, "Up/Down move  Left/Right tab  Esc close  F10 hide", Tone::Dim)}));
  show_panel(Panel{COLUMNS, std::move(rows)});
}

// The classic panel for the menu as it stands, shown from the next present.
void show(const State& s) {
  const usize page = s.menu.page;
  if (page == TAB_CONTROLS) {
    show_controls(s);
    return;
  }
  const std::vector<usize> list = on_page(s, page);
  const usize at = std::min(s.menu.cursor[page], list.empty() ? usize{0} : list.size() - 1);
  const usize top = s.menu.top[page];
  std::vector<Row> rows;
  rows.push_back(title_row(page));
  rows.push_back(
      row(Band::Plain,
          {span(1, texts::text(page == TAB_PICTURE ? "menu.page_about.picture" : "menu.page_about.untested"), Tone::Dim),
           span(WHEN_AT + 6, std::format("{}/{}", at + 1, list.size()), Tone::Dim)}));
  rows.push_back(rule());
  for (usize slot = 0; slot < VISIBLE; ++slot) {
    if (top + slot >= list.size()) {
      rows.push_back(row(Band::Plain));
      continue;
    }
    const usize o = list[top + slot];
    const bool selected = top + slot == at;
    if (special(o)) {
      const std::string_view label = o == STYLE_ROW    ? "look.menu_style.label"
                                     : o == EXPORT_ROW ? "look.share.export.label"
                                                       : "look.share.import.label";
      const std::string_view value = o == STYLE_ROW    ? "look.menu_style.classic"
                                     : o == EXPORT_ROW ? "look.share.export.value"
                                                       : "look.share.import.value";
      rows.push_back(row(selected ? Band::Selected : Band::Plain,
                         {span(LABEL_AT, texts::text(label), selected ? Tone::Heading : Tone::Text),
                          span(VALUE_AT, texts::text(value), Tone::Value),
                          span(WHEN_AT, texts::text("menu.when.now"), Tone::Now)}));
      continue;
    }
    const Opt& opt = s.opts[o];
    std::vector<Span> spans{span(LABEL_AT, setting_label(*opt.def), selected ? Tone::Heading : Tone::Text)};
    if (opt.env) {
      spans.push_back(span(VALUE_AT, opt.env->first, Tone::Fixed));
      spans.push_back(span(WHEN_AT, texts::text("menu.when.env"), Tone::Fixed));
    } else {
      const bool editing = selected && s.menu.edit.has_value();
      spans.push_back(span(VALUE_AT,
                           editing ? std::format("< {} >", display_text(opt, pick_of(*s.menu.edit)))
                                   : display_text(opt, opt.wanted),
                           Tone::Value));
      const auto [w, t] = when_text(when_of(opt, s.live));
      spans.push_back(span(WHEN_AT, w, t));
    }
    // A value longer than its column: the when-column gives way to it.
    if (std::any_of(spans.begin(), spans.end(), [](const Span& sp) {
          return sp.column == VALUE_AT && static_cast<u16>(texts::display_width(sp.text)) >= WHEN_AT - VALUE_AT;
        }))
      std::erase_if(spans, [](const Span& sp) { return sp.column == WHEN_AT; });
    rows.push_back(row(selected ? Band::Selected : Band::Plain, std::move(spans)));
  }
  rows.push_back(rule());
  const std::optional<usize> cursor_row = at < list.size() ? std::optional<usize>(list[at]) : std::nullopt;
  const Opt* const selected = cursor_row && !special(*cursor_row) ? &s.opts[*cursor_row] : nullptr;
  std::vector<std::string> about;
  if (selected != nullptr) {
    about = detail::wrap(setting_about(*selected->def), COLUMNS - 2);
  } else if (cursor_row == STYLE_ROW) {
    about = detail::wrap(texts::text("look.menu_style.about"), COLUMNS - 2);
  } else if (cursor_row == EXPORT_ROW) {
    const std::string_view args[] = {kExportFileName};
    about = detail::wrap(texts::format("look.share.export.about", args), COLUMNS - 2);
  } else if (cursor_row) {
    about = detail::wrap(texts::text("look.share.import.about"), COLUMNS - 2);
  }
  push_lines(rows, std::move(about), ABOUT_ROWS, Tone::Text);
  std::string effect;
  Tone effect_tone = Tone::Dim;
  std::string state_line;
  if (selected != nullptr) {
    if (selected->env && selected->def->env) {
      const std::string_view args[] = {*selected->def->env, selected->env->first};
      effect = texts::format("menu.effect.env", args);
      effect_tone = Tone::Fixed;
    } else {
      const When when = when_of(*selected, s.live);
      const bool at_once = when.tag == When::Tag::Now || when.tag == When::Tag::Reset;
      effect_tone = at_once ? Tone::Now : Tone::Later;
      if (selected->wanted != selected->running && !at_once) {
        const std::string running = display_text(*selected, selected->running);
        const std::string_view args[] = {running};
        state_line = texts::format("menu.status.this_run", args);
      } else {
        state_line = ours_status(selected->def->target);
      }
      effect = when_localized(when);
    }
  }
  push_lines(rows, detail::wrap(effect, COLUMNS - 2), EFFECT_ROWS, effect_tone);
  rows.push_back(row(Band::Plain, {span(1, s.menu.note ? *s.menu.note : state_line, Tone::Later)}));
  if (s.manager == nullptr && selected != nullptr && selected->def->target.in_block())
    rows.back() = row(Band::Plain, {span(1, texts::text("menu.status.no_hooks"), Tone::Fixed)});
  rows.push_back(rule());
  rows.push_back(
      row(Band::Plain, {span(1, texts::text(s.menu.edit ? "menu.hints.edit" : "menu.hints.browse"), Tone::Dim)}));
  show_panel(Panel{COLUMNS, std::move(rows)});
}

void close(State& s, Instant now) {
  s.menu.open = false;
  g_menu_open.store(false, std::memory_order_relaxed);
  s.menu.edit.reset();
  s.menu.repeat.reset();
  s.menu.note.reset();
  s.menu.swallow = Swallow::start(s.menu.held, s.menu.last_pad_buttons, s.menu.last_vks, now);
  hide_panel();
}

void keep_cursor_in_view(State& s) {
  const usize page = s.menu.page;
  const usize at = s.menu.cursor[page];
  usize& top = s.menu.top[page];
  if (at < top) {
    top = at;
  } else if (at >= top + VISIBLE) {
    top = at + 1 - VISIBLE;
  }
}

// The file's value of option `o` becomes `to`: written to the file at once,
// and given to the title at once or at the next start.
void change(State& s, usize o, Pick to) {
  Opt& opt = s.opts[o];
  if (opt.wanted == to) return;
  const std::string was = opt.text(opt.wanted);
  const Setting& def = *opt.def;
  opt.wanted = to;
  s.file.set(def.key, to ? def.choices[*to].text : std::string_view("default"), def.page);
  const std::string shown = utf8(s.path);
  std::string why;
  const std::string saved = save(s.path, s.file.text(), &why) ? std::format("written to {}", shown)
                                                               : std::format("not written to {} ({})", shown, why);
  const When w = when_of(opt, s.live);
  std::string when;
  if (w.tag == When::Tag::Start) {
    when = std::format("at the next start ({})", w.reason);
  } else if (!def.target.in_block()) {
    opt.running = to;
    ours(def.target, to ? std::optional<double>(def.choices[*to].value) : std::nullopt);
    when = w.tag == When::Tag::Now ? "at once, by the layer" : "at the title's frame reset, which the layer asks for";
  } else {
    opt.queued = to;
    g_queued.store(true, std::memory_order_release);
    when = w.tag == When::Tag::Now ? "at once" : "at once, by the title's frame reset";
  }
  say("settings       menu: {} {} -> {}, {}; {}", def.key, was, opt.text(to), when, saved);
}

void act_on_controls(State& s, u32 act, Instant now) {
  const usize count = std::size(kControlRows);
  const usize at = std::min(s.menu.cursor[TAB_CONTROLS], count - 1);
  s.menu.note.reset();
  if (act & UP) {
    s.menu.cursor[TAB_CONTROLS] = (at + count - 1) % count;
  } else if (act & DOWN) {
    s.menu.cursor[TAB_CONTROLS] = (at + 1) % count;
  } else if (act & (LEFT | PREV_PAGE)) {
    s.menu.page = (TAB_CONTROLS + PAGE_COUNT - 1) % PAGE_COUNT;
  } else if (act & (RIGHT | NEXT_PAGE)) {
    s.menu.page = (TAB_CONTROLS + 1) % PAGE_COUNT;
  } else if (act & CONFIRM) {
    s.menu.note = std::string(kControlsReadOnly);
  } else if (act & BACK) {
    close(s, now);
    return;
  }
  keep_cursor_in_view(s);
}

void act_on(State& s, u32 act, Instant now) {
  const usize page = s.menu.page;
  if (page == TAB_CONTROLS) {
    act_on_controls(s, act, now);
    return;
  }
  const std::vector<usize> list = on_page(s, page);
  if (list.empty()) return;
  const usize at = std::min(s.menu.cursor[page], list.size() - 1);
  const usize o = list[at];
  s.menu.note.reset();
  if (special(o) && (act & CONFIRM)) {
    s.menu.note = std::string(o == STYLE_ROW ? kNoNewLook : o == EXPORT_ROW ? kNoExport : kNoImport);
    return;
  }
  if (s.menu.edit && !special(o)) {
    const usize e = *s.menu.edit;
    const usize n = s.opts[o].def->choices.size() + 1;
    if (act & (UP | LEFT)) {
      s.menu.edit = (e + n - 1) % n;
    } else if (act & (DOWN | RIGHT)) {
      s.menu.edit = (e + 1) % n;
    } else if (act & CONFIRM) {
      s.menu.edit.reset();
      change(s, o, pick_of(e));
    } else if (act & BACK) {
      s.menu.edit.reset();
    }
    return;
  }
  if (act & UP) {
    s.menu.cursor[page] = (at + list.size() - 1) % list.size();
  } else if (act & DOWN) {
    s.menu.cursor[page] = (at + 1) % list.size();
  } else if (act & (LEFT | PREV_PAGE)) {
    s.menu.page = (page + PAGE_COUNT - 1) % PAGE_COUNT;
  } else if (act & (RIGHT | NEXT_PAGE)) {
    s.menu.page = (page + 1) % PAGE_COUNT;
  } else if ((act & CONFIRM) && !special(o)) {
    const Opt& opt = s.opts[o];
    if (opt.def->env && opt.env) {
      const std::string_view args[] = {*opt.def->env};
      s.menu.note = texts::format("menu.note.fixed_by_env", args);
    } else {
      s.menu.edit = index_of(opt.wanted);
    }
  } else if (act & BACK) {
    close(s, now);
    return;
  }
  keep_cursor_in_view(s);
}

}  // namespace

void from_pad(bool pad) noexcept {
  const std::lock_guard lock(g_mu);
  if (g_state) g_state->menu.pad = pad;
}

bool is_open() noexcept { return g_menu_open.load(std::memory_order_relaxed); }

bool input_with_state(u32 held, u32 pad_buttons, std::span<const u8> raw_vks) {
  return detail::input_at(held, pad_buttons, raw_vks, detail::Clock::now());
}

namespace detail {

bool input_at(u32 held, u32 pad_buttons, std::span<const u8> raw_vks, Instant now) {
  const std::lock_guard lock(g_mu);
  if (!g_state) return false;
  State& s = *g_state;
  s.menu.last_pad_buttons = pad_buttons;
  s.menu.last_vks.assign(raw_vks.begin(), raw_vks.end());
  const u32 pressed = held & ~s.menu.held;
  s.menu.held = held;
  if ((pressed & FIRST_PERSON) && host().first_person_on) {
    const auto o = std::find_if(s.opts.begin(), s.opts.end(),
                                [](const Opt& x) { return x.def->target.tag == Tag::FirstPerson; });
    if (o != s.opts.end()) {
      // Its choices are off, on.
      change(s, static_cast<usize>(o - s.opts.begin()), Pick{host().first_person_on() ? usize{0} : usize{1}});
      if (s.menu.open) show(s);
    }
  }
  if (pressed & TOGGLE) {
    if (s.menu.open) {
      close(s, now);
    } else {
      s.menu.open = true;
      g_menu_open.store(true, std::memory_order_relaxed);
      s.menu.swallow.reset();
      show(s);
    }
    return true;
  }
  if (!s.menu.open) {
    const std::optional<std::pair<u32, u32>> snapshot =
        s.menu.swallow ? std::optional(std::pair(s.menu.swallow->actions(), s.menu.swallow->pad_buttons()))
                       : std::nullopt;
    const PostClose step = post_close_step(s.menu.swallow, held, pad_buttons, raw_vks, now);
    if (step.expired_while_held && snapshot)
      warn("settings menu: post-close input swallow expired after {} ms with closing input still held actions={} "
           "pad_buttons={}",
           SWALLOW_MAX.count(), held & snapshot->first, pad_buttons & snapshot->second);
    return step.block;
  }
  u32 act = pressed;
  if (pressed & DIRECTIONS) {
    const u32 d = pressed & DIRECTIONS;
    s.menu.repeat = std::pair(d & (0u - d), now + REPEAT_AFTER);
  } else if (s.menu.repeat && (held & s.menu.repeat->first) == 0) {
    s.menu.repeat.reset();
  } else if (s.menu.repeat && now >= s.menu.repeat->second) {
    act |= s.menu.repeat->first;
    s.menu.repeat = std::pair(s.menu.repeat->first, now + REPEAT_EVERY);
  }
  if (act != 0) {
    act_on(s, act, now);
    if (s.menu.open) show(s);
  }
  return true;
}

std::optional<Panel> shown_for_test() {
  const std::lock_guard lock(g_shown_mu);
  return g_shown;
}

void reset_for_test() {
  {
    const std::lock_guard lock(g_mu);
    if (g_state) g_state->menu = Menu{};
  }
  g_menu_open.store(false, std::memory_order_relaxed);
  const std::lock_guard lock(g_shown_mu);
  g_shown.reset();
}

}  // namespace detail

}  // namespace menu

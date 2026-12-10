// Fifth part of the runtime: the settings file, the rain height range, the
// media module's URL rule.
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "check.h"
#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/game/hooks.h"
#include "larp/game/settings.h"
#include "larp/hle/modules/media.h"
#include "larp/hle/rainrange.h"
#include "larp/hle/settings.h"
#include "larp/hle/settings_file.h"

namespace {

using namespace larp;
namespace sfile = larp::hle::settings::file;
namespace gs = larp::game::settings;
namespace media = larp::hle::media;

gs::Choice choice(std::string_view text, double value) {
  gs::Choice c{};
  c.text = text;
  c.value = value;
  return c;
}

gs::Setting with_choices(std::span<const gs::Choice> choices) {
  gs::Setting s{};
  s.choices = choices;
  return s;
}

constexpr std::string_view kHeader =
    "; The compatibility layer's settings for this title: the title's graphics settings, which the\n"
    "; console build has no menu for, and the layer's own options.\n"
    ";\n"
    "; `default` leaves the title's own value (the layer's, for one of the layer's options): with every key at\n"
    "; default this file changes nothing. The menu over the game (F10) shows the same options and writes\n"
    "; each change here at once, keeping these comments. An environment variable that sets the same thing\n"
    "; (each option's comment names it) wins over this file. Unknown keys and values not listed are\n"
    "; reported in the log and ignored.\n"
    "\n"
    "; Settings whose effect was read in the title's code.\n"
    "[picture]\n";

}  // namespace

// Settings file.

TEST(settings_file_default_text_round_trip) {
  const std::string text = sfile::default_text();
  REQUIRE(text.size() > kHeader.size());
  CHECK(std::string_view(text).substr(0, kHeader.size()) == kHeader);
  CHECK(text.find("\n; Untested: settings the title reads whose effect on this host is not known. Quality levels:\n"
                  "; low, medium, high, ultra.\n[untested]\n") != std::string::npos);
  CHECK(text.find('\r') == std::string::npos);
  CHECK(text.back() == '\n');

  const sfile::File file = sfile::File::parse(text);
  CHECK(file.text() == text);
  CHECK(file.strays().empty());

  std::vector<std::string_view> keys;
  for (const gs::Page page : {gs::Page::Picture, gs::Page::Untested}) {
    for (const gs::Setting& s : gs::SETTINGS) {
      if (s.page != page) continue;
      keys.push_back(s.key);
      std::string block = "\n; ";
      block += s.label;
      block += ". ";
      block += s.about;
      block += "\n; Values: ";
      block += sfile::values(s);
      block += ". ";
      block += sfile::when(s.when);
      if (s.env) {
        block += " ";
        block += *s.env;
        block += " wins over it.";
      }
      block += "\n";
      block += s.key;
      block += " = default\n";
      CHECK(text.find(block) != std::string::npos);
    }
  }
  // The layer's own keys follow the options, in their `[layer]` section.
  for (const std::string_view key : larp::hle::settings::LAYER_KEYS) keys.push_back(key);
  CHECK(text.find("\n; Layer settings read at startup.\n[layer]\n") != std::string::npos);
  const auto entries = file.entries();
  REQUIRE(entries.size() == keys.size());
  for (usize i = 0; i < entries.size(); ++i) {
    CHECK(entries[i].key == keys[i]);
    CHECK(entries[i].value == "default");
  }
  // The output size is an option of the file (the released build's table).
  CHECK(text.find("\nresolution = default\n") != std::string::npos);
}

TEST(settings_file_disk_round_trip) {
  const std::string text = sfile::default_text();
  const Path path = check::work_dir() / "hle5_settings_test.ini";
  const auto wrote =
      write_file_atomic(path, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
  CHECK(wrote.has_value());
  if (wrote) {
    auto mapped = MappedFile::open_read(path);
    CHECK(mapped.has_value());
    if (mapped) {
      const auto bytes = mapped->bytes();
      const std::string_view read(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      CHECK(read == text);
      CHECK(sfile::File::parse(read).text() == text);
    }
  }
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

namespace {
std::vector<std::pair<std::string, std::string>> entries_of(const sfile::File& file) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const sfile::Entry& e : file.entries()) out.emplace_back(std::string(e.key), std::string(e.value));
  return out;
}
using Pairs = std::vector<std::pair<std::string, std::string>>;
}  // namespace

// Upstream 57c878ee: a_plain_value_ends_at_its_first_semicolon_or_hash_as_before
TEST(settings_file_a_plain_value_ends_at_its_first_semicolon_or_hash_as_before) {
  const sfile::File file =
      sfile::File::parse("[picture]\na = x;note\nb = x#note\nc = x ; note\nd = ; nothing\ne = D:\\C# games\n");
  CHECK((entries_of(file) == Pairs{{"a", "x"}, {"b", "x"}, {"c", "x"}, {"d", ""}, {"e", "D:\\C"}}));
}

// Upstream 11a3ee0b: a_quoted_value_keeps_its_semicolons_and_hashes
TEST(settings_file_a_quoted_value_keeps_its_semicolons_and_hashes) {
  const sfile::File file = sfile::File::parse(
      "[untested]\n"
      "a = \"D:\\My #1 games\\cache\" ; mine\n"
      "b = \"E:\\a ; b\"#note\n"
      "c = \"D:\\C# games\"\n"
      "d = \" padded \"\n"
      "e = \"no end ; cut\n"
      "f = \"\"a\" b\" ; q\n"
      "g = \"a\"junk ; j\n"
      "h = a\"b\n"
      "i = \"b\" ; x\"\n"
      "j = \"b\" ; x\"y\n"
      "k = \"D:\\games\" ; \"old\"\n");
  CHECK((entries_of(file) == Pairs{{"a", "D:\\My #1 games\\cache"},
                                   {"b", "E:\\a ; b"},
                                   {"c", "D:\\C# games"},
                                   {"d", " padded "},
                                   {"e", "\"no end"},
                                   {"f", "\"a\" b"},
                                   {"g", "\"a\"junk"},
                                   {"h", "a\"b"},
                                   {"i", "b"},
                                   {"j", "b"},
                                   {"k", "D:\\games"}}));
  // The comments, as a save that replaces each value keeps them.
  sfile::File saved = file;
  for (const char* key : {"a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k"}) {
    saved.set(key, "v", gs::Page::Untested);
  }
  CHECK(saved.text() ==
        "[untested]\na = v ; mine\nb = v #note\nc = v\nd = v\ne = v ; cut\nf = v ; q\ng = v ; j\nh = v\n"
        "i = v ; x\"\nj = v ; x\"y\nk = v ; \"old\"\n");
}

// Upstream 57c878ee / 11a3ee0b: a_folder_saved_from_the_menu_reads_back_whole
TEST(settings_file_a_folder_saved_from_the_menu_reads_back_whole) {
  for (const std::string folder : {"D:\\My #1 games\\cache", "D:\\My ; archive\\cache", "D:\\C# games", "E:\\a;b",
                                   "\"foo", "\"a\" b\"", " x\" "}) {
    sfile::File file = sfile::File::parse("[untested]\npipeline_cache_dir = D:\\old ; moved\n");
    file.set("pipeline_cache_dir", folder, gs::Page::Untested);
    const std::string want = "[untested]\npipeline_cache_dir = \"" + folder + "\" ; moved\n";
    CHECK(file.text() == want);
    CHECK((entries_of(file) == Pairs{{"pipeline_cache_dir", folder}}));
    // Saved again, the comment is still found after the quotes.
    file.set("pipeline_cache_dir", folder, gs::Page::Untested);
    CHECK(file.text() == want);
  }
  // A value that needs no quotes is written plain, as before.
  sfile::File file = sfile::File::parse("[untested]\npipeline_cache_dir = \"D:\\x #1\"\n");
  file.set("pipeline_cache_dir", "D:\\larp cache", gs::Page::Untested);
  CHECK(file.text() == "[untested]\npipeline_cache_dir = D:\\larp cache\n");
}

TEST(settings_file_set_exact_text) {
  sfile::File file = sfile::File::parse("; c\n[picture]\na = 1 ; note\nb = 2\n\n[untested]\nc = 3\n");
  // The replaced line's inline comment stays after the new value.
  file.set("a", "9", gs::Page::Picture);
  CHECK(file.text() == "; c\n[picture]\na = 9 ; note\nb = 2\n\n[untested]\nc = 3\n");
  file.set("d", "4", gs::Page::Picture);
  CHECK(file.text() == "; c\n[picture]\na = 9 ; note\nb = 2\nd = 4\n\n[untested]\nc = 3\n");
  file.set("e", "5", gs::Page::Untested);
  CHECK(file.text() == "; c\n[picture]\na = 9 ; note\nb = 2\nd = 4\n\n[untested]\nc = 3\ne = 5\n");

  sfile::File none = sfile::File::parse("x = 1\n");
  none.set("k", "v", gs::Page::Picture);
  CHECK(none.text() == "x = 1\n\n[picture]\nk = v\n");

  sfile::File empty_section = sfile::File::parse("[picture]\n[untested]\n");
  empty_section.set("k", "v", gs::Page::Picture);
  CHECK(empty_section.text() == "[picture]\nk = v\n[untested]\n");

  sfile::File twice = sfile::File::parse("a = 1\na = 2\n");
  twice.set("a", "3", gs::Page::Untested);
  CHECK(twice.text() == "a = 1\na = 3\n");

  sfile::File empty = sfile::File::parse("");
  CHECK(empty.text() == "\n");
  empty.set("k", "v", gs::Page::Untested);
  CHECK(empty.text() == "\n[untested]\nk = v\n");
}

TEST(settings_file_lines_and_malformed) {
  // CRLF and a missing final newline.
  CHECK(sfile::File::parse("a = 1\r\nb = 2\r\n").text() == "a = 1\nb = 2\n");
  CHECK(sfile::File::parse("a = 1").text() == "a = 1\n");
  CHECK(sfile::File::parse("a = 1\n\n").text() == "a = 1\n\n");

  const sfile::File file = sfile::File::parse(
      "garbage\n"            // 1: stray
      "[unclosed\n"          // 2: stray
      "  # comment\n"        // 3
      "\t; comment\n"        // 4
      "\n"                   // 5
      "[section]\n"          // 6
      "[sec] trailing\n"     // 7: stray
      "  k = v # c\n"        // 8
      "k2=v=w ; c\n"         // 9
      "= x\n"                // 10: an entry with an empty key
      "key =\n"              // 11
      "\xC2\xA0n = 1\xE3\x80\x80\n");  // 12: Unicode spaces trimmed
  const auto strays = file.strays();
  REQUIRE(strays.size() == 3);
  CHECK(strays[0] == 1);
  CHECK(strays[1] == 2);
  CHECK(strays[2] == 7);
  const auto entries = file.entries();
  REQUIRE(entries.size() == 5);
  CHECK(entries[0].line == 8);
  CHECK(entries[0].key == "k");
  CHECK(entries[0].value == "v");
  CHECK(entries[1].line == 9);
  CHECK(entries[1].key == "k2");
  CHECK(entries[1].value == "v=w");
  CHECK(entries[2].line == 10);
  CHECK(entries[2].key.empty());
  CHECK(entries[2].value == "x");
  CHECK(entries[3].line == 11);
  CHECK(entries[3].key == "key");
  CHECK(entries[3].value.empty());
  CHECK(entries[4].line == 12);
  CHECK(entries[4].key == "n");
  CHECK(entries[4].value == "1");
}

TEST(settings_file_values_and_when) {
  CHECK(sfile::section(gs::Page::Picture) == "picture");
  CHECK(sfile::section(gs::Page::Untested) == "untested");

  const std::vector<gs::Choice> five = {choice("1", 1), choice("2", 2), choice("3", 3), choice("4", 4),
                                        choice("5", 5)};
  CHECK(sfile::values(with_choices(five)) == "default, 1 to 5");
  const std::vector<gs::Choice> four = {choice("1", 1), choice("2", 2), choice("3", 3), choice("4", 4)};
  CHECK(sfile::values(with_choices(four)) == "default, 1, 2, 3, 4");
  const std::vector<gs::Choice> other_value = {choice("1", 1), choice("2", 2), choice("3", 30), choice("4", 4),
                                               choice("5", 5)};
  CHECK(sfile::values(with_choices(other_value)) == "default, 1, 2, 3, 4, 5");
  const std::vector<gs::Choice> gap = {choice("1", 1), choice("2", 2), choice("4", 4), choice("5", 5),
                                       choice("6", 6)};
  CHECK(sfile::values(with_choices(gap)) == "default, 1, 2, 4, 5, 6");
  const std::vector<gs::Choice> words = {choice("low", 0), choice("medium", 1)};
  CHECK(sfile::values(with_choices(words)) == "default, low, medium");
  CHECK(sfile::values(with_choices({})) == "default");

  CHECK(sfile::when(gs::When::now()) == "Takes effect at once.");
  CHECK(sfile::when(gs::When::reset()) ==
        "Takes effect at once: the title makes its renderer's resources again.");
  CHECK(sfile::when(gs::When::start("read once")) == "Takes effect at the next start (read once).");
}

// Rain height range.

TEST(rainrange_copy_and_read) {
  namespace rr = larp::hle::rainrange;
  const auto bits_at = [](uptr at) {
    u32 v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
    return v;
  };

  alignas(8) static u8 phase[0x40] = {};
  const float top = 12.5f;
  const float bottom = -3.25f;
  std::memcpy(phase + 0x10, &top, sizeof top);
  std::memcpy(phase + 0x14, &bottom, sizeof bottom);
  const uptr phase_at = reinterpret_cast<uptr>(&phase[0]);

  // Before the hooks: the copy itself, zero, and no prepare is taken.
  const uptr copy = rr::read();
  REQUIRE(copy != 0);
  CHECK(bits_at(copy) == 0);
  CHECK(bits_at(copy + 4) == 0);
  rr::prepared(phase_at);
  CHECK(bits_at(copy) == 0);
  CHECK(bits_at(copy + 4) == 0);

  static game::hooks::RainHeightRange table{};
  table.range_at = 0x10;
  rr::hooked(table);
  const uptr base = rr::read();
  CHECK(base + 0x10 == copy);

  rr::prepared(phase_at);
  float got_top = 0;
  float got_bottom = 0;
  std::memcpy(&got_top, reinterpret_cast<const void*>(base + 0x10), sizeof got_top);
  std::memcpy(&got_bottom, reinterpret_cast<const void*>(base + 0x14), sizeof got_bottom);
  CHECK(got_top == top);
  CHECK(got_bottom == bottom);

  // The phase moves on; the copy stays until the next prepare.
  const float next = 99.0f;
  std::memcpy(phase + 0x10, &next, sizeof next);
  std::memcpy(&got_top, reinterpret_cast<const void*>(rr::read() + 0x10), sizeof got_top);
  CHECK(got_top == top);

  // A second table is ignored.
  static game::hooks::RainHeightRange other{};
  other.range_at = 0x20;
  rr::hooked(other);
  CHECK(rr::read() == base);
}

// Media.

TEST(media_percent_decode) {
  using media::detail::percent_decode;
  CHECK(percent_decode("a%20b") == "a b");
  CHECK(percent_decode("%41%42c") == "ABc");
  CHECK(percent_decode("%zz") == "%zz");
  CHECK(percent_decode("100%") == "100%");
  CHECK(percent_decode("%4") == "%4");
  CHECK(percent_decode("%41%4") == "A%4");
  CHECK(percent_decode("%+a") == "\n");
  CHECK(percent_decode("%-1") == "%-1");
  CHECK(percent_decode("%E4%BD%A0") == "\xE4\xBD\xA0");
  CHECK(percent_decode("%FF") == "\xEF\xBF\xBD");
  CHECK(percent_decode("") == "");
}

TEST(media_local_refuses_network) {
  using media::detail::local;
  using media::detail::Refusal;
  const auto refused = [](std::wstring_view url, std::string_view scheme, std::string_view host) {
    const auto r = local(url);
    return !r.has_value() && r.error() == Refusal{std::string(scheme), std::string(host)};
  };
  CHECK(refused(L"http://example.com/a.mp4", "http", "example.com"));
  CHECK(refused(L"http://example.com:8080/a.mp4", "http", "example.com:8080"));
  CHECK(refused(L"RTSP://Host/x", "rtsp", "Host"));
  CHECK(refused(L"mailto:someone", "mailto", ""));
  CHECK(refused(L"\\\\server\\share\\a.mp4", "unc", "server"));
  CHECK(refused(L"//server/share/a.mp4", "unc", "server"));
  CHECK(refused(L"\\\\?\\UNC\\server\\share\\a.mp4", "unc", "server"));
  CHECK(refused(L"\\\\?\\Volume{x}\\a.mp4", "unc", "Volume{x}"));
  CHECK(refused(L"file://other/C:/x.mp4", "file", "other"));
  // file: URLs whose path is a network path (06c7b857: after decoding, two or
  // more leading separators).
  CHECK(refused(L"file:////server/share/video.mp4", "unc", "server"));
  CHECK(refused(L"file:\\\\server\\share\\video.mp4", "unc", "server"));
  CHECK(refused(L"file://localhost//server/share/video.mp4", "unc", "server"));
  CHECK(refused(L"file:///%2Fserver/share/video.mp4", "unc", "server"));
  CHECK(refused(L"file:///%5Cserver/share/video.mp4", "unc", "server"));
}

TEST(media_local_accepts_files) {
  using media::detail::local;
  const auto accepted = [](std::wstring_view url, std::wstring_view expected) {
    const auto r = local(url);
    return r.has_value() && *r == expected;
  };
  // Relative paths and files without a drive go to the host as they are.
  CHECK(accepted(L"movies\\a.bik", L"movies\\a.bik"));
  CHECK(accepted(L"a b:c", L"a b:c"));
  CHECK(accepted(L"file:relative/path.mp4", L"file:relative/path.mp4"));
  CHECK(accepted(L"", L""));
  // Paths with a drive (C: is not one of our virtual drives here).
  CHECK(accepted(L"C:\\movies\\a.bik", L"C:\\movies\\a.bik"));
  CHECK(accepted(L"\\\\?\\C:\\movies\\a.bik", L"\\\\?\\C:\\movies\\a.bik"));
  CHECK(accepted(L"file:///C:/a%20b/c.mp4", L"C:\\a b\\c.mp4"));
  CHECK(accepted(L"file://localhost/C:/x.mp4", L"C:\\x.mp4"));
  CHECK(accepted(L"FILE://LocalHost/C:/x.mp4", L"C:\\x.mp4"));
  CHECK(accepted(L"file:C:/x.mp4", L"C:\\x.mp4"));
  CHECK(accepted(L"file:/C:/game/video.mp4", L"C:\\game\\video.mp4"));
  CHECK(accepted(L"file:movies/intro.mp4", L"file:movies/intro.mp4"));
}

TEST(media_constants_and_null) {
  static_assert(media::kNoInterface == static_cast<media::Hresult>(0x80004002u));
  static_assert(media::kPointer == static_cast<media::Hresult>(0x80004003u));
  static_assert(media::kUnsupportedScheme == static_cast<media::Hresult>(0xC00D36C3u));
  CHECK(media::MFCreateSourceResolver(nullptr) == media::kPointer);
}

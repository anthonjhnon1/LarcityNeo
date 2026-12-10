// refdiff golden-match <out> <golden>: cmake/RefdiffGolden.cmake's second look, for the tests that set
// LOCALIZED_TEXT, when the output is not the golden line for line. Those goldens hold the English texts that
// FormatMessageW gives for HRESULT/NTSTATUS codes (host_device_win.cpp's system_message, descriptor_host_win.cpp's
// hresult_text); Windows answers in the display language, and a Windows with no English installed has no English
// text to give. This mode accepts the output when the number of lines is the golden's and every line that differs
// differs only where the output holds this machine's text for a code and the golden holds that code's English text
// from kEnglish below (the whole text, or the same line of a text of several lines):
// - on a line that writes codes, a text counts only as its own code's: the code written right after it as
//   " (0x########)", or else the line's only code;
// - a line that writes no code (a log line may carry the text alone) may hold any of the codes' texts.
// Everything else on the line must be the golden's, byte for byte. A code missing from kEnglish never matches.
// Exit 0 when it matches, 1 when not, 2 on a bad call.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "larp/gpu/host_device.h"

namespace {

// The English texts the goldens hold, as an English Windows gives them.
constexpr std::pair<DWORD, const char*> kEnglish[] = {
    {0x00000000, "The operation completed successfully."},
    {0x80004002, "No such interface supported"},
    {0x80004005, "Unspecified error"},
    {0x8007000E, "Not enough memory resources are available to complete this operation."},
    {0x80070057, "The parameter is incorrect."},
    {0x887A0002,
     "The object was not found. If calling IDXGIFactory::EnumAdaptes, there is no adapter with the specified ordinal."},
    {0x887A0004, "The specified device interface or feature level is not supported on this system."},
    {0x887A0005,
     "The GPU device instance has been suspended. Use GetDeviceRemovedReason to determine the appropriate action."},
    {0x887A0006,
     "The GPU will not respond to more commands, most likely because of an invalid command passed by the calling "
     "application."},
    {0x887A0022, "A resource is not available at the time of the call, but may become available later."},
    {0xD0000022,
     "{Access Denied}\r\nA process has requested access to an object, but has not been granted those access rights."},
};

// Lines as `cmake -E compare_files --ignore-eol` reads them: split at '\n', trailing '\r's dropped, inner ones kept
// (a message's own "\r\n" reaches a text-mode stdout as "\r\r\n").
std::optional<std::vector<std::string>> read_lines(const char* path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::vector<std::string> lines;
  std::string line;
  while (std::getline(in, line)) {
    while (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(line);
  }
  return lines;
}

// descriptor_host_win.cpp's hresult_text without the code: the message, non-ASCII as '?', trailing CR/LF/space cut.
std::string ascii_text(DWORD code) {
  wchar_t wide[256];
  const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, wide,
                                 256, nullptr);
  std::string message;
  for (DWORD i = 0; i < n; ++i) message.push_back(wide[i] < 0x80 ? static_cast<char>(wide[i]) : '?');
  while (!message.empty() && (message.back() == '\r' || message.back() == '\n' || message.back() == ' '))
    message.pop_back();
  return message;
}

bool hex8_at(std::string_view s, std::size_t i) {
  if (i + 10 > s.size() || s[i] != '0' || (s[i + 1] != 'x' && s[i + 1] != 'X')) return false;
  if (i > 0 && std::isxdigit(static_cast<unsigned char>(s[i - 1]))) return false;
  for (std::size_t k = i + 2; k < i + 10; ++k)
    if (!std::isxdigit(static_cast<unsigned char>(s[k]))) return false;
  return i + 10 == s.size() || !std::isxdigit(static_cast<unsigned char>(s[i + 10]));
}

std::vector<DWORD> codes_on(std::string_view line) {
  std::vector<DWORD> codes;
  for (std::size_t i = 0; i + 10 <= line.size(); ++i)
    if (hex8_at(line, i))
      codes.push_back(static_cast<DWORD>(std::strtoul(std::string(line.substr(i + 2, 8)).c_str(), nullptr, 16)));
  return codes;
}

std::vector<std::string> lines_of(const std::string& text) {
  std::vector<std::string> lines;
  for (std::size_t at = 0; at < text.size();) {
    const std::size_t stop = std::min(text.find_first_of("\r\n", at), text.size());
    lines.push_back(text.substr(at, stop - at));
    at = text.find_first_not_of("\r\n", stop);
    if (at == std::string::npos) break;
  }
  return lines;
}

// This machine's texts for a code, each with the English text it stands for: the whole message as both writers write
// it, and each line of a message of several lines (an NTSTATUS's "{Access Denied}" and its sentence), which the
// output writes on lines of their own. Empty for a code missing from kEnglish.
const std::map<std::string, std::string>& pairs_of(DWORD code) {
  static std::map<DWORD, std::map<std::string, std::string>> cache;
  if (const auto it = cache.find(code); it != cache.end()) return it->second;
  std::map<std::string, std::string> pairs;
  const auto english = std::find_if(std::begin(kEnglish), std::end(kEnglish),
                                    [&](const auto& e) { return e.first == code; });
  if (english != std::end(kEnglish)) {
    const std::string theirs = english->second;
    for (const std::string& mine : {larp::gpu::host::system_message(static_cast<int>(code)), ascii_text(code)}) {
      if (mine.empty()) continue;
      pairs.emplace(mine, theirs);
      const auto mine_lines = lines_of(mine);
      const auto their_lines = lines_of(theirs);
      if (mine_lines.size() > 1 && mine_lines.size() == their_lines.size())
        for (std::size_t k = 0; k < mine_lines.size(); ++k) pairs.emplace(mine_lines[k], their_lines[k]);
    }
  }
  return cache.emplace(code, std::move(pairs)).first->second;
}

// The output line with this machine's texts (longest first) as holes, matched against the golden line: each hole
// must be, in the golden, exactly the English text its text stands for. `fits(text, end)` says whether a text ending
// at `end` may be a hole there.
template <typename Fits>
bool matches(const std::string& out, const std::string& golden, const std::vector<std::string>& texts,
             const std::map<std::string, std::string>& english, Fits fits) {
  std::size_t o = 0, g = 0;
  bool any = false;
  while (o < out.size()) {
    const auto t = std::find_if(texts.begin(), texts.end(), [&](const std::string& s) {
      return out.compare(o, s.size(), s) == 0 && fits(s, o + s.size());
    });
    if (t == texts.end()) {
      if (g >= golden.size() || golden[g] != out[o]) return false;
      ++o, ++g;
      continue;
    }
    const std::string& theirs = english.at(*t);
    if (golden.compare(g, theirs.size(), theirs) != 0) return false;
    o += t->size();
    g += theirs.size();
    any = true;
  }
  return any && g == golden.size();
}

std::vector<std::string> longest_first(const std::map<std::string, std::string>& pairs) {
  std::vector<std::string> texts;
  for (const auto& entry : pairs) texts.push_back(entry.first);
  std::stable_sort(texts.begin(), texts.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
  return texts;
}

int differs(std::size_t i, const std::string& out, const std::string& golden, const char* why) {
  std::printf("golden-match: line %zu differs beyond system text (%s)\n  out:    %s\n  golden: %s\n", i + 1, why,
              out.c_str(), golden.c_str());
  return 1;
}

}  // namespace

int golden_match_run(int argc, char** argv) {
  if (argc != 4) {
    std::fprintf(stderr, "usage: refdiff golden-match <out> <golden>\n");
    return 2;
  }
  const auto out = read_lines(argv[2]);
  const auto golden = read_lines(argv[3]);
  if (!out || !golden) {
    std::fprintf(stderr, "golden-match: cannot read %s\n", out ? argv[3] : argv[2]);
    return 2;
  }
  if (out->size() != golden->size()) {
    std::printf("golden-match: %zu lines, the golden has %zu\n", out->size(), golden->size());
    return 1;
  }
  std::map<std::string, std::string> all;
  for (const auto& [code, text] : kEnglish) all.insert(pairs_of(code).begin(), pairs_of(code).end());
  const auto all_texts = longest_first(all);
  std::size_t localized = 0;
  for (std::size_t i = 0; i < out->size(); ++i) {
    const std::string& o = (*out)[i];
    const std::string& g = (*golden)[i];
    if (o == g) continue;
    const auto codes = codes_on(o);
    if (codes.empty()) {
      const auto any = [](const std::string&, std::size_t) { return true; };
      if (!matches(o, g, all_texts, all, any)) return differs(i, o, g, "not a code's text and its English text");
      ++localized;
      continue;
    }
    std::map<std::string, std::string> line_pairs;
    for (const DWORD code : codes) line_pairs.insert(pairs_of(code).begin(), pairs_of(code).end());
    // A text must be its own code's: the code written right after it as " (0x########)" (error_text, hresult_text),
    // or, with no such code after it, the line's only code.
    const bool one_code = std::all_of(codes.begin(), codes.end(), [&](DWORD c) { return c == codes.front(); });
    const auto fits = [&](const std::string& text, std::size_t end) {
      if (end + 13 <= o.size() && o.compare(end, 2, " (") == 0 && hex8_at(o, end + 2) && o[end + 12] == ')')
        return pairs_of(codes_on(std::string_view(o).substr(end + 2, 10)).front()).contains(text);
      return one_code && pairs_of(codes.front()).contains(text);
    };
    if (!matches(o, g, longest_first(line_pairs), line_pairs, fits))
      return differs(i, o, g, "not its own code's text and that code's English text");
    ++localized;
  }
  std::printf("golden-match: equal but for this machine's system text on %zu lines\n", localized);
  return 0;
}

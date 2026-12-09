#include "cli.h"

#include <array>
#include <charconv>

namespace larp::app {

namespace {

constexpr std::array<std::string_view, 4> kRustOnly = {"inspect", "census", "lib-exports", "shader-info"};

std::unexpected<std::string> fail(std::string text) { return std::unexpected<std::string>(std::move(text)); }

std::expected<u64, std::string> megabytes(std::string_view flag, std::string_view value) {
  if (const std::optional<u64> mb = parse_budget_mb(value)) return *mb;
  return fail("error: invalid value '" + std::string(value) + "' for '" + std::string(flag) +
              " <MB>': budget must be a positive integer in MB (1..=" + std::to_string(kMaxBudgetMb) + ")");
}

// `larp nv-profile [--mb <MB>] [--remove] [--exe <EXE>]...`, `args` after the command's name.
std::expected<NvProfileArgs, std::string> nv_profile(std::span<const std::string> args) {
  NvProfileArgs out;
  for (usize i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    std::optional<std::string_view> inline_value;
    if (const usize eq = arg.find('='); arg.starts_with("--") && eq != std::string_view::npos) {
      inline_value = arg.substr(eq + 1);
      arg = arg.substr(0, eq);
    }
    if (arg == "--remove") {
      if (inline_value) return fail("error: unexpected value for '--remove'");
      if (out.remove) return fail("error: the argument '--remove' cannot be used multiple times");
      out.remove = true;
      continue;
    }
    if (arg != "--mb" && arg != "--exe") return fail("error: unexpected argument '" + args[i] + "' found");
    const std::string_view shown = arg == "--mb" ? "--mb <MB>" : "--exe <EXE>";
    // A value is not another option: `--exe --remove` names no executable.
    if (!inline_value && (i + 1 >= args.size() || args[i + 1].starts_with('-')))
      return fail("error: a value is required for '" + std::string(shown) + "' but none was supplied");
    const std::string_view value = inline_value ? *inline_value : std::string_view(args[++i]);
    if (arg == "--exe") {
      out.exes.emplace_back(value);
      continue;
    }
    if (out.mb) return fail("error: the argument '--mb <MB>' cannot be used multiple times");
    // As Rust's `u32::from_str`; which sizes there are is the command's to say.
    u32 mb = 0;
    const std::string_view digits = value.starts_with('+') ? value.substr(1) : value;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), mb);
    if (ec != std::errc{} || end != digits.data() + digits.size() || digits.empty())
      return fail("error: invalid value '" + std::string(value) + "' for '--mb <MB>': not a number of MiB");
    out.mb = mb;
  }
  // The Rust's `conflicts_with_all`.
  if (out.remove && out.mb) return fail("error: the argument '--remove' cannot be used with '--mb <MB>'");
  if (out.remove && !out.exes.empty()) return fail("error: the argument '--remove' cannot be used with '--exe <EXE>'");
  return out;
}

// `larp translate [--validate] [--pipelines] [--list] [--jobs <N>] [PATHS]...`
std::expected<TranslateArgs, std::string> parse_translate(std::span<const std::string> args) {
  TranslateArgs out;
  for (usize i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    std::optional<std::string_view> inline_value;
    if (const usize eq = arg.find('='); arg.starts_with("--") && eq != std::string_view::npos) {
      inline_value = arg.substr(eq + 1);
      arg = arg.substr(0, eq);
    }
    if (arg == "--validate") {
      if (inline_value) return fail("error: unexpected value for '--validate'");
      out.validate = true;
    } else if (arg == "--pipelines") {
      if (inline_value) return fail("error: unexpected value for '--pipelines'");
      out.pipelines = true;
    } else if (arg == "--list") {
      if (inline_value) return fail("error: unexpected value for '--list'");
      out.list = true;
    } else if (arg == "--jobs" || arg == "-j") {
      if (!inline_value && i + 1 >= args.size()) {
        return fail("error: a value is required for '--jobs <JOBS>' but none was supplied");
      }
      const std::string_view value = inline_value ? *inline_value : std::string_view(args[++i]);
      usize n = 0;
      const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
      if (ec != std::errc{} || end != value.data() + value.size() || value.empty() || n == 0) {
        return fail("error: invalid value '" + std::string(value) + "' for '--jobs <JOBS>': must be >= 1");
      }
      out.jobs = n;
    } else if (arg.starts_with("--")) {
      return fail("error: unexpected argument '" + std::string(arg) + "' found");
    } else {
      out.paths.emplace_back(arg);
    }
  }
  return out;
}

}  // namespace

std::optional<u64> parse_budget_mb(std::string_view value) noexcept {
  // As Rust's `u64::from_str`: digits, with one `+` allowed before them.
  if (value.starts_with('+')) value.remove_prefix(1);
  u64 n = 0;
  const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
  if (ec != std::errc{} || end != value.data() + value.size() || value.empty() || value.front() == '-')
    return std::nullopt;
  if (n < 1 || n > kMaxBudgetMb) return std::nullopt;
  return n;
}

std::string_view usage() noexcept {
  return "Run an Xbox Series title natively on Windows\n"
         "\n"
         "Usage: larp [OPTIONS] <COMMAND>\n"
         "\n"
         "Commands:\n"
         "  run       Prepare, map and bind a title executable; with --execute, run it\n"
         "            larp run <EXE> [--unimplemented <trap|zero>] [--strict] [--execute]\n"
         "                     [--console <series-x|series-s>] [--stream-budget <MB>]\n"
         "                     [--card-budget <MB>] [-- <TITLE_ARGS>...]\n"
         "  config    Show the paths the environment gives (LARP_GAME_DIR, LARP_CACHE_DIR,\n"
         "            LARP_DATA_DIR) and check them\n"
         "  zip-logs  Bundle the latest logs and settings into a ZIP. Review it for personal\n"
         "            information before sharing\n"
         "  nv-profile  Inspect or set NVIDIA's shader heap (driver setting 0x001ABC0F) to 1024\n"
         "            or 2048 MiB to prevent 0x887A0005 Device Lost crashes\n"
         "            larp nv-profile [--mb <MB>] [--remove] [--exe <EXE>]...\n"
         "              --mb <MB>    Set the shader heap to 1024 or 2048 MiB (requires Administrator)\n"
         "              --remove     Remove the \"Larp (shader heap)\" profile (requires Administrator)\n"
         "              --exe <EXE>  Extra executable names to include alongside larp.exe\n"
         "  translate  Translate shaders found in files or directories and tally outcomes\n"
         "            larp translate [--validate] [--list] [--jobs <N>] [PATHS]...\n"
         "\n"
         "Options:\n"
         "      --lang <TAG>  Display language (e.g. en, de, fr, es, pl, pt-BR, ru, tr, zh-CN, zh-TW, auto)\n"
         "  -h, --help     Print help\n"
         "  -V, --version  Print version\n";
}

std::expected<Cli, std::string> parse(std::span<const std::string> args) {
  Cli cli;
  // `--lang` is global: before the command or among its arguments.
  std::vector<std::string> kept;
  kept.reserve(args.size());
  for (usize i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "--") {
      kept.insert(kept.end(), args.begin() + static_cast<std::ptrdiff_t>(i), args.end());
      break;
    }
    if (arg == "--lang") {
      if (i + 1 >= args.size()) return fail("error: a value is required for '--lang <TAG>' but none was supplied");
      cli.lang = args[++i];
    } else if (arg.starts_with("--lang=")) {
      cli.lang = std::string(arg.substr(7));
    } else {
      kept.push_back(args[i]);
    }
  }
  args = kept;
  if (args.empty()) return fail("error: no command given\n\n" + std::string(usage()));
  const std::string_view command = args[0];
  if (command == "--help" || command == "-h" || command == "help") return cli;
  if (command == "--version" || command == "-V") {
    cli.command = Command::Version;
    return cli;
  }
  if (command == "config" || command == "zip-logs") {
    if (args.size() > 1) return fail("error: unexpected argument '" + args[1] + "' found");
    cli.command = command == "config" ? Command::Config : Command::ZipLogs;
    return cli;
  }
  if (command == "nv-profile") {
    if (args.size() > 1 && (args[1] == "--help" || args[1] == "-h")) return cli;
    auto parsed = nv_profile(args.subspan(1));
    if (!parsed) return fail(std::move(parsed.error()));
    cli.command = Command::NvProfile;
    cli.nv_profile = std::move(*parsed);
    return cli;
  }
  if (command == "translate") {
    if (args.size() > 1 && (args[1] == "--help" || args[1] == "-h")) return cli;
    auto parsed = parse_translate(args.subspan(1));
    if (!parsed) return fail(std::move(parsed.error()));
    cli.command = Command::Translate;
    cli.translate = std::move(*parsed);
    return cli;
  }
  for (const std::string_view rust : kRustOnly) {
    if (command == rust) {
      cli.command = Command::NotPorted;
      cli.name = std::string(command);
      return cli;
    }
  }
  if (command != "run") return fail("error: unrecognized subcommand '" + std::string(command) + "'");

  cli.command = Command::Run;
  RunArgs& run = cli.run;
  bool have_exe = false;
  for (usize i = 1; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--") {
      run.title_args.assign(args.begin() + static_cast<std::ptrdiff_t>(i) + 1, args.end());
      break;
    }
    if (arg.starts_with("--")) {
      // `--flag value` or `--flag=value`.
      std::optional<std::string_view> inline_value;
      if (const usize eq = arg.find('='); eq != std::string_view::npos) {
        inline_value = arg.substr(eq + 1);
        arg = arg.substr(0, eq);
      }
      const auto value = [&]() -> std::expected<std::string_view, std::string> {
        if (inline_value) return *inline_value;
        if (i + 1 >= args.size())
          return fail("error: a value is required for '" + std::string(arg) + "' but none was supplied");
        return std::string_view(args[++i]);
      };
      const auto no_value = [&]() -> std::expected<void, std::string> {
        if (inline_value) return fail("error: unexpected value for '" + std::string(arg) + "'");
        return {};
      };
      if (arg == "--strict") {
        if (auto ok = no_value(); !ok) return fail(ok.error());
        run.strict = true;
      } else if (arg == "--execute") {
        if (auto ok = no_value(); !ok) return fail(ok.error());
        run.execute = true;
      } else if (arg == "--unimplemented") {
        const auto v = value();
        if (!v) return fail(v.error());
        if (*v == "trap") {
          run.unimplemented = Unimplemented::Trap;
        } else if (*v == "zero") {
          run.unimplemented = Unimplemented::Zero;
        } else {
          return fail("error: invalid value '" + std::string(*v) +
                      "' for '--unimplemented <UNIMPLEMENTED>'\n  [possible values: trap, zero]");
        }
      } else if (arg == "--console") {
        const auto v = value();
        if (!v) return fail(v.error());
        if (*v == "series-x") {
          run.console = ConsoleArg::SeriesX;
        } else if (*v == "series-s") {
          run.console = ConsoleArg::SeriesS;
        } else {
          return fail("error: invalid value '" + std::string(*v) +
                      "' for '--console <CONSOLE>'\n  [possible values: series-x, series-s]");
        }
      } else if (arg == "--stream-budget" || arg == "--card-budget") {
        const auto v = value();
        if (!v) return fail(v.error());
        const auto mb = megabytes(arg, *v);
        if (!mb) return fail(mb.error());
        (arg == "--stream-budget" ? run.stream_budget : run.card_budget) = *mb;
      } else {
        return fail("error: unexpected argument '" + std::string(arg) + "' found");
      }
      continue;
    }
    if (have_exe) return fail("error: unexpected argument '" + std::string(arg) + "' found");
    run.exe = std::string(arg);
    have_exe = true;
  }
  if (!have_exe) return fail("error: the following required arguments were not provided:\n  <EXE>");
  return cli;
}

}  // namespace larp::app

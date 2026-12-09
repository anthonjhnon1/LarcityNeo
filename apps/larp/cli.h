// `larp`'s command line (port of apps/larp main.rs's clap definitions, for
// the commands the C++ build has: `run`, `config`, `zip-logs` and
// `nv-profile`). Same spelling of commands, flags and values as the Rust.
#pragma once

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"

namespace larp::app {

// What unimplemented imports do when called.
enum class Unimplemented : u8 { Trap, Zero };
// The console model the title sees (device type, memory).
enum class ConsoleArg : u8 { SeriesX, SeriesS };

struct RunArgs {
  std::string exe;  // UTF-8
  Unimplemented unimplemented = Unimplemented::Trap;
  // Disable host pass-through (everything must be implemented by us).
  bool strict = false;
  // Actually start the title. Without it, stop after binding.
  bool execute = false;
  // Without it, the one chosen in the settings menu, else Series X.
  std::optional<ConsoleArg> console;
  // The title's budget for streamed memory in MB, lower only.
  std::optional<u64> stream_budget;
  // The budget of the card's memory the layer goes by, in MB.
  std::optional<u64> card_budget;
  // Arguments for the title, after `--`.
  std::vector<std::string> title_args;

  friend bool operator==(const RunArgs&, const RunArgs&) = default;
};

enum class Command : u8 {
  Run,
  Config,
  ZipLogs,
  NvProfile,
  Census,
  Help,       // `--help`, `-h`, `help`
  Version,    // `--version`, `-V`
  NotPorted,  // a command of the Rust the C++ build does not have yet
};

// `larp census [--strict] [--missing] [PATHS]...`
struct CensusArgs {
  std::vector<std::string> paths;
  // Do not count host pass-through as covered.
  bool strict = false;
  // List every missing `dll!function`, most used first.
  bool missing = false;

  friend bool operator==(const CensusArgs&, const CensusArgs&) = default;
};

// `larp nv-profile`: without an option, the shader heap's size as the driver
// has it for each executable.
struct NvProfileArgs {
  // `--mb <MB>`: set the shader heap to 1024 or 2048 MiB.
  std::optional<u32> mb;
  // `--remove`: remove our profile. Not with `--mb` or `--exe`.
  bool remove = false;
  // `--exe <EXE>`, any number of times: executable names besides larp's own.
  std::vector<std::string> exes;

  friend bool operator==(const NvProfileArgs&, const NvProfileArgs&) = default;
};

// The largest budget `--stream-budget` and `--card-budget` take, in MB.
inline constexpr u64 kMaxBudgetMb = 1'048'576;

// A budget in MB as the command line and the menu's file write it: a whole
// number in 1..=kMaxBudgetMb.
[[nodiscard]] std::optional<u64> parse_budget_mb(std::string_view value) noexcept;

struct Cli {
  Command command = Command::Help;
  // `--lang <TAG>` (global): the display language asked for. The C++ build
  // has the English texts only; the tag is taken and said by `config`.
  std::optional<std::string> lang;
  RunArgs run;
  NvProfileArgs nv_profile;
  CensusArgs census;
  // For NotPorted: the command as written.
  std::string name;
};

// `args` without the program name. The error is the text to print.
[[nodiscard]] std::expected<Cli, std::string> parse(std::span<const std::string> args);

[[nodiscard]] std::string_view usage() noexcept;

}  // namespace larp::app

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "autoswap/types.h"

namespace autoswap {

struct Config {
  std::string profile = "daily";
  double high_percent = 85.0;  // start trimming when RAM used >= this
  double low_percent = 75.0;   // stop trimming when RAM used <= this
  double interval_s = 2.0;     // how often to check memory
  double idle_s = 30.0;        // app must be idle this long to be trimmed
  double cooldown_s = 120.0;   // wait this long before trimming the same app
  int max_per_cycle = 2;       // most apps trimmed in one check
  std::uint64_t min_rss_bytes = 50 * kMiB;  // ignore apps smaller than this
  double active_cpu_percent = 2.0;  // CPU use (of one core) that counts as active
  std::vector<std::string> protected_names;  // never trimmed
  bool dry_run = false;  // only report what would be trimmed
  bool verbose = false;
};

enum class Command { Help, Version, Check, Status, Run, Trim };

struct ParseResult {
  bool ok = false;
  std::string error;
  Command command = Command::Help;
  Config config;
  int trim_pid = -1;
};

// Parses the command line, without the program name.
ParseResult parse_args(const std::vector<std::string>& args);

std::string usage_text();

}  // namespace autoswap

#include "autoswap/config.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <sstream>

namespace autoswap {

namespace {

struct Profile {
  const char* name;
  const char* about;
  double high_percent;
  double low_percent;
  double interval_s;
  double idle_s;
  double cooldown_s;
  int max_per_cycle;
  std::vector<std::string> protect;
};

const std::vector<Profile>& profiles() {
  static const std::vector<Profile> all = {
      {"daily", "balanced: browser, chat, office apps", 85, 75, 2, 30, 120, 2,
       {}},
      {"gaming",
       "starts early and acts fast so the game keeps its RAM; keeps voice "
       "chat and recording safe",
       75, 65, 1, 15, 60, 4, {"discord", "obs", "obs64", "teamspeak", "ts3client"}},
      {"coding",
       "keeps editors, language servers and compilers in RAM; waits longer "
       "before calling an app idle",
       85, 75, 2, 60, 120, 2,
       {"code", "code-insiders", "cursor", "devenv", "idea", "idea64",
        "pycharm", "pycharm64", "clion", "clion64", "xcode", "clangd",
        "clang", "clang++", "clang-cl", "gcc", "g++", "cc1", "cc1plus", "ld",
        "ld.lld", "lld", "lld-link", "link", "cl", "msbuild", "ninja", "make",
        "cmake", "rustc", "cargo", "rust-analyzer", "go", "gopls", "node",
        "java", "docker", "dockerd", "com.docker.*", "qemu*", "vmmem",
        "postgres", "mysqld", "redis-server", "mongod"}},
      {"llm",
       "keeps local model servers in RAM and pushes everything else out "
       "first",
       80, 70, 2, 30, 90, 3,
       {"ollama", "ollama_llama_server", "llama-server", "llama-cli",
        "lm studio", "lms", "koboldcpp", "vllm", "python", "python3"}},
  };
  return all;
}

const Profile* find_profile(const std::string& name) {
  for (const auto& p : profiles()) {
    if (name == p.name) return &p;
  }
  return nullptr;
}

std::optional<double> to_number(const std::string& s) {
  if (s.empty()) return std::nullopt;
  errno = 0;
  char* end = nullptr;
  const double v = std::strtod(s.c_str(), &end);
  if (errno != 0 || end != s.c_str() + s.size() || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

std::optional<long> to_integer(const std::string& s) {
  if (s.empty()) return std::nullopt;
  errno = 0;
  char* end = nullptr;
  const long v = std::strtol(s.c_str(), &end, 10);
  if (errno != 0 || end != s.c_str() + s.size()) return std::nullopt;
  return v;
}

std::string trim_spaces(const std::string& s) {
  const auto b = s.find_first_not_of(" \t");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t");
  return s.substr(b, e - b + 1);
}

std::vector<std::string> split_list(const std::string& s) {
  std::vector<std::string> out;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, ',')) {
    item = trim_spaces(item);
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

ParseResult fail(std::string message) {
  ParseResult r;
  r.ok = false;
  r.error = std::move(message);
  return r;
}

}  // namespace

ParseResult parse_args(const std::vector<std::string>& args) {
  ParseResult r;
  if (args.empty()) {
    r.ok = true;
    r.command = Command::Help;
    return r;
  }

  std::size_t i = 1;
  const std::string& cmd = args[0];
  if (cmd == "help" || cmd == "--help" || cmd == "-h") {
    r.command = Command::Help;
  } else if (cmd == "version" || cmd == "--version") {
    r.command = Command::Version;
  } else if (cmd == "check") {
    r.command = Command::Check;
  } else if (cmd == "status") {
    r.command = Command::Status;
  } else if (cmd == "run") {
    r.command = Command::Run;
  } else if (cmd == "trim") {
    r.command = Command::Trim;
    if (args.size() < 2) return fail("trim needs a process id, e.g. autoswap trim 1234");
    const auto pid = to_integer(args[1]);
    if (!pid || *pid <= 0) return fail("not a process id: " + args[1]);
    r.trim_pid = static_cast<int>(*pid);
    i = 2;
  } else if (cmd == "power") {
    r.command = Command::Power;
    if (args.size() > 1 && args[1].rfind("--", 0) != 0) {
      const auto secs = to_integer(args[1]);
      if (!secs || *secs <= 0) return fail("power needs a number of seconds above 0");
      r.power_seconds = static_cast<int>(*secs);
      i = 2;
    }
  } else if (cmd == "reset") {
    r.command = Command::Reset;
  } else if (cmd == "guard") {
    r.command = Command::Guard;
    if (args.size() < 3) return fail("guard needs a process id and a state file");
    const auto pid = to_integer(args[1]);
    if (!pid || *pid <= 0) return fail("not a process id: " + args[1]);
    r.guard_pid = static_cast<int>(*pid);
    r.guard_state_path = args[2];
    i = 3;
  } else {
    return fail("unknown command: " + cmd);
  }

  std::string profile_name = "daily";
  std::optional<double> high, low, interval, idle, cooldown, freeze_after;
  std::optional<long> max_per_cycle, min_rss_mb;
  std::vector<std::string> extra_protect;
  bool dry_run = false;
  bool verbose = false;
  bool no_eco = false, no_boost = false, freeze = false, always = false;

  for (; i < args.size(); ++i) {
    const std::string& opt = args[i];
    if (opt == "--dry-run") {
      dry_run = true;
      continue;
    }
    if (opt == "--verbose" || opt == "-v") {
      verbose = true;
      continue;
    }
    if (opt == "--no-eco" || opt == "--no-boost" || opt == "--freeze" ||
        opt == "--always") {
      no_eco |= opt == "--no-eco";
      no_boost |= opt == "--no-boost";
      freeze |= opt == "--freeze";
      always |= opt == "--always";
      continue;
    }
    if (i + 1 >= args.size()) return fail("missing value after " + opt);
    const std::string& value = args[++i];

    auto number = [&](std::optional<double>& out) {
      out = to_number(value);
      return out.has_value();
    };
    auto integer = [&](std::optional<long>& out) {
      out = to_integer(value);
      return out.has_value();
    };

    bool good = true;
    if (opt == "--profile") {
      profile_name = value;
    } else if (opt == "--high") {
      good = number(high);
    } else if (opt == "--low") {
      good = number(low);
    } else if (opt == "--interval") {
      good = number(interval);
    } else if (opt == "--idle") {
      good = number(idle);
    } else if (opt == "--cooldown") {
      good = number(cooldown);
    } else if (opt == "--max-per-cycle") {
      good = integer(max_per_cycle);
    } else if (opt == "--min-rss") {
      good = integer(min_rss_mb);
    } else if (opt == "--freeze-after") {
      good = number(freeze_after);
    } else if (opt == "--protect") {
      for (auto& n : split_list(value)) extra_protect.push_back(n);
    } else {
      return fail("unknown option: " + opt);
    }
    if (!good) return fail("not a number: " + opt + " " + value);
  }

  const Profile* prof = find_profile(profile_name);
  if (!prof) {
    return fail("unknown profile: " + profile_name +
                " (use daily, gaming, coding or llm)");
  }

  Config& c = r.config;
  c.profile = prof->name;
  c.high_percent = high.value_or(prof->high_percent);
  c.low_percent = low.value_or(prof->low_percent);
  c.interval_s = interval.value_or(prof->interval_s);
  c.idle_s = idle.value_or(prof->idle_s);
  c.cooldown_s = cooldown.value_or(prof->cooldown_s);
  c.max_per_cycle = static_cast<int>(max_per_cycle.value_or(prof->max_per_cycle));
  if (min_rss_mb) {
    if (*min_rss_mb < 0) return fail("--min-rss must be 0 or more");
    c.min_rss_bytes = static_cast<std::uint64_t>(*min_rss_mb) * kMiB;
  }
  c.protected_names = prof->protect;
  for (auto& n : extra_protect) c.protected_names.push_back(n);
  c.dry_run = dry_run;
  c.verbose = verbose;

  if (c.high_percent <= 0 || c.high_percent > 100) {
    return fail("--high must be between 1 and 100");
  }
  if (c.low_percent < 0 || c.low_percent >= 100) {
    return fail("--low must be between 0 and 99");
  }
  if (c.low_percent >= c.high_percent) {
    return fail("--low must be below --high");
  }
  if (c.interval_s <= 0) return fail("--interval must be more than 0");
  if (c.idle_s < 0) return fail("--idle must be 0 or more");
  if (c.cooldown_s < 0) return fail("--cooldown must be 0 or more");
  if (c.max_per_cycle < 1) return fail("--max-per-cycle must be 1 or more");
  c.eco = !no_eco;
  c.boost = !no_boost;
  c.freeze = freeze;
  c.always = always;
  c.freeze_after_s = freeze_after.value_or(c.freeze_after_s);
  if (c.freeze_after_s <= 0) return fail("--freeze-after must be more than 0");

  r.ok = true;
  return r;
}

std::string usage_text() {
  std::ostringstream os;
  os << "autoswap " << kVersion
     << " - pushes idle background apps to swap on your NVMe before RAM runs out\n"
        "\n"
        "Usage:\n"
        "  autoswap check  [options]     check this machine: will autoswap work here?\n"
        "  autoswap status [options]     show RAM, swap and what could be trimmed\n"
        "  autoswap run    [options]     keep watching RAM and trim when needed (Ctrl+C stops)\n"
        "  autoswap trim <pid>           push one process to swap now\n"
        "  autoswap power [SECONDS]      measure watts and heat (default 30 s)\n"
        "  autoswap reset                put every app autoswap slowed or froze back to normal\n"
        "  autoswap help | version\n"
        "\n"
        "Options:\n"
        "  --profile NAME        daily (default), gaming, coding, llm\n"
        "  --high PCT            start trimming when RAM use reaches PCT\n"
        "  --low PCT             stop trimming when RAM use drops to PCT\n"
        "  --interval SEC        seconds between checks\n"
        "  --idle SEC            an app must be idle this long before it is trimmed\n"
        "  --cooldown SEC        wait this long before trimming the same app again\n"
        "  --max-per-cycle N     trim at most N apps per check\n"
        "  --min-rss MB          ignore apps using less than MB of RAM (default 50)\n"
        "  --protect a,b,c       never slow, freeze or trim these apps (adds to the profile's list)\n"
        "  --no-eco              do not slow background apps\n"
        "  --no-boost            do not raise the app in use\n"
        "  --freeze              pause apps idle in the background (off by default)\n"
        "  --freeze-after SEC    idle this long before freezing (default 600)\n"
        "  --always              act even when the machine is calm (for testing)\n"
        "  --dry-run             only print what would be trimmed or slowed\n"
        "  -v, --verbose         print RAM use on every check\n"
        "\n"
        "Profiles:\n";
  for (const auto& p : profiles()) {
    os << "  " << p.name << std::string(9 - std::string(p.name).size(), ' ')
       << "high " << p.high_percent << "% / low " << p.low_percent << "%, idle "
       << p.idle_s << "s - " << p.about << "\n";
  }
  return os.str();
}

}  // namespace autoswap

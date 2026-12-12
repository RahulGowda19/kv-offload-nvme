// autoswap is single-threaded, so std::localtime is safe; this silences the
// "unsafe function" warning from the Microsoft C runtime headers.
#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/engine.h"
#include "autoswap/platform.h"
#include "autoswap/policy.h"
#include "autoswap/sysinfo.h"

using namespace autoswap;

namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

std::string human(std::uint64_t bytes) {
  char buf[32];
  if (bytes >= kGiB) {
    std::snprintf(buf, sizeof(buf), "%.1f GB",
                  static_cast<double>(bytes) / static_cast<double>(kGiB));
  } else {
    std::snprintf(buf, sizeof(buf), "%.0f MB",
                  static_cast<double>(bytes) / static_cast<double>(kMiB));
  }
  return buf;
}

std::string clock_now() {
  const std::time_t t = std::time(nullptr);
  const std::tm* tm = std::localtime(&t);
  char buf[16] = "--:--:--";
  if (tm) std::strftime(buf, sizeof(buf), "%H:%M:%S", tm);
  return buf;
}

void print_memory(const MemoryStatus& m, const Config& c) {
  std::printf("RAM    %s of %s used (%.0f%%); trims from %.0f%% down to %.0f%%\n",
              human(m.used_bytes()).c_str(), human(m.total_bytes).c_str(),
              m.used_percent(), c.high_percent, c.low_percent);
  std::printf("Swap   %s of %s used\n", human(m.swap_used_bytes).c_str(),
              human(m.swap_total_bytes).c_str());
}

void print_setup_notes(Platform& p, const MemoryStatus& m) {
  if (!p.can_trim()) {
    std::printf("\nNote: %s\n", p.trim_note().c_str());
  } else if (m.swap_total_bytes == 0) {
    std::printf(
        "\nWarning: no swap or pagefile found. Trimmed memory has nowhere to "
        "go; create a swap file on your NVMe first (see README).\n");
  }
}

std::string join(const std::vector<std::string>& parts) {
  std::string out;
  for (const auto& s : parts) {
    if (s.empty()) continue;
    if (!out.empty()) out += " | ";
    out += s;
  }
  return out;
}

const char* level_tag(CheckLevel level) {
  switch (level) {
    case CheckLevel::Ok: return "[ OK ]";
    case CheckLevel::Info: return "[INFO]";
    case CheckLevel::Warn: return "[WARN]";
    case CheckLevel::Fail: return "[FAIL]";
  }
  return "[ ?? ]";
}

// Exit code: 0 ready, 1 needs setup first, 3 monitor only (2 = bad usage).
int cmd_check(Platform& p, const Config& c, const std::string& self_path) {
  const SystemReport s = p.system_report();
  const Assessment a = assess(s);

  std::printf("autoswap %s system check\n\n", kVersion);
  std::printf("System    %s\n",
              join({s.os_version, s.kernel.empty() ? "" : "kernel " + s.kernel, s.arch})
                  .c_str());
  std::printf("Hardware  %s\n",
              join({s.model, s.cpu_name, std::to_string(s.cpu_count) + " CPUs"}).c_str());
  std::printf("RAM       %s total, %.0f%% used now\n",
              human(s.memory.total_bytes).c_str(), s.memory.used_percent());
  if (s.swap_managed_by_os) {
    std::printf("Swap      %s, %s used (managed by %s)\n",
                human(s.memory.swap_total_bytes).c_str(),
                human(s.memory.swap_used_bytes).c_str(), s.os.c_str());
  } else {
    std::printf("Swap      %s, %s used\n", human(s.memory.swap_total_bytes).c_str(),
                human(s.memory.swap_used_bytes).c_str());
    for (const auto& area : s.swap_areas) {
      std::printf("          %s -> %s%s%s\n", area.where.c_str(),
                  area.device.empty() ? "" : area.device.c_str(),
                  area.device.empty() ? "" : ", ", disk_kind_label(area.kind));
    }
  }
  std::printf("\n");

  for (const auto& item : a.items) {
    std::printf("%s %-11s %s\n", level_tag(item.level), item.title.c_str(),
                item.detail.c_str());
    if (!item.fix.empty()) std::printf("       %-11s fix: %s\n", "", item.fix.c_str());
  }

  const bool needs_sudo = s.os == "Linux" && !s.has_permission;
  const std::string start = std::string(needs_sudo ? "sudo " : "") + self_path +
                            " run --profile " + c.profile;
  switch (a.readiness) {
    case Readiness::Ready:
      std::printf("\nResult: READY. autoswap will push idle apps to swap on this machine.\n");
      std::printf("Start:  %s\n", start.c_str());
      return 0;
    case Readiness::NeedsSetup:
      std::printf("\nResult: NOT READY YET. Fix the [FAIL] items above, then run the check again.\n");
      return 1;
    case Readiness::MonitorOnly:
      std::printf(
          "\nResult: MONITOR ONLY. autoswap can show memory pressure and the "
          "biggest idle apps here, but cannot trim them.\n");
      std::printf("Start:  %s\n", start.c_str());
      return 3;
  }
  return 0;
}

int cmd_status(Platform& p, const Config& c) {
  const auto m = p.memory_status();
  std::printf("autoswap %s on %s, profile '%s'\n\n", kVersion, p.name().c_str(),
              c.profile.c_str());
  print_memory(m, c);
  print_setup_notes(p, m);

  auto procs = p.list_processes();
  std::sort(procs.begin(), procs.end(),
            [](const ProcessInfo& a, const ProcessInfo& b) {
              return a.rss_bytes > b.rss_bytes;
            });

  SelectionContext ctx;
  ctx.self_pid = p.self_pid();
  ctx.foreground_pid = p.foreground_pid();

  std::size_t can_trim = 0;
  std::uint64_t can_trim_bytes = 0;
  for (const auto& proc : procs) {
    if (classify(proc, c, ctx) == Verdict::Candidate) {
      ++can_trim;
      can_trim_bytes += proc.rss_bytes;
    }
  }

  // Where trimming is impossible (macOS), "can trim" would be a false promise.
  const bool trims = p.can_trim();
  std::printf("\nBiggest apps:\n%8s  %9s  %-16s  %s\n", "PID", "RAM", "STATUS",
              "NAME");
  const std::size_t shown = std::min<std::size_t>(procs.size(), 15);
  for (std::size_t i = 0; i < shown; ++i) {
    const auto& proc = procs[i];
    const Verdict v = classify(proc, c, ctx);
    const char* label =
        (v == Verdict::Candidate && !trims) ? "could close" : verdict_label(v);
    std::printf("%8d  %9s  %-16s  %s\n", proc.pid, human(proc.rss_bytes).c_str(),
                label, proc.name.c_str());
  }
  if (trims) {
    std::printf(
        "\n%zu apps (%s) can be trimmed when RAM gets tight. 'run' also waits "
        "until an app has been idle for %.0f s.\n",
        can_trim, human(can_trim_bytes).c_str(), c.idle_s);
  } else {
    std::printf(
        "\n%zu apps (%s) are ones autoswap would trim on Windows or Linux. "
        "Closing idle ones frees RAM here.\n",
        can_trim, human(can_trim_bytes).c_str());
  }
  return 0;
}

int cmd_trim(Platform& p, int pid) {
  if (!p.can_trim()) {
    std::fprintf(stderr, "%s\n", p.trim_note().c_str());
    return 1;
  }
  std::string name = "?";
  for (const auto& proc : p.list_processes()) {
    if (proc.pid == pid) name = proc.name;
  }
  const auto r = p.trim(pid);
  if (!r.ok) {
    std::fprintf(stderr, "Could not trim %s (pid %d): %s\n", name.c_str(), pid,
                 r.message.c_str());
    return 1;
  }
  std::printf("Trimmed %s (pid %d): %s in RAM before, %s after\n", name.c_str(),
              pid, human(r.bytes_before).c_str(), human(r.bytes_after).c_str());
  return 0;
}

int cmd_run(Platform& p, const Config& c) {
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  p.lower_own_priority();

  std::printf("autoswap %s on %s, profile '%s'%s\n", kVersion, p.name().c_str(),
              c.profile.c_str(), c.dry_run ? " (dry run: nothing is trimmed)" : "");
  print_memory(p.memory_status(), c);
  std::printf("Checks every %.1f s; an app must be idle %.0f s; up to %d apps per check.\n",
              c.interval_s, c.idle_s, c.max_per_cycle);
  if (!c.protected_names.empty()) {
    std::printf("Protected:");
    for (const auto& n : c.protected_names) std::printf(" %s", n.c_str());
    std::printf("\n");
  }
  print_setup_notes(p, p.memory_status());
  std::printf("Press Ctrl+C to stop.\n\n");
  std::fflush(stdout);

  Engine engine(p, c);
  bool hinted = false;
  const auto start = std::chrono::steady_clock::now();
  while (!g_stop) {
    const double now =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    const auto r = engine.run_cycle(now);
    const std::string t = clock_now();

    if (r.state_changed) {
      if (r.trimming && r.trim_supported) {
        std::printf("[%s] RAM at %.0f%%: freeing about %s from idle apps\n",
                    t.c_str(), r.memory.used_percent(), human(r.bytes_needed).c_str());
      } else if (r.trimming) {
        std::printf(
            "[%s] RAM at %.0f%%, %s over the low mark. Monitor only here: "
            "'autoswap status' lists the apps worth closing.\n",
            t.c_str(), r.memory.used_percent(), human(r.bytes_needed).c_str());
      } else {
        std::printf("[%s] RAM back to %.0f%%: idle\n", t.c_str(),
                    r.memory.used_percent());
      }
    } else if (c.verbose) {
      std::printf("[%s] RAM %.0f%%, swap %s used%s\n", t.c_str(),
                  r.memory.used_percent(), human(r.memory.swap_used_bytes).c_str(),
                  r.trimming ? ", trimming" : "");
    }

    for (const auto& a : r.actions) {
      const auto& proc = a.process;
      if (a.dry_run) {
        std::printf("[%s] would trim %s (pid %d, %s)\n", t.c_str(),
                    proc.name.c_str(), proc.pid, human(proc.rss_bytes).c_str());
      } else if (a.result.ok) {
        std::printf("[%s] trimmed %s (pid %d): %s moved out of RAM\n", t.c_str(),
                    proc.name.c_str(), proc.pid,
                    human(a.result.freed_bytes()).c_str());
      } else {
        std::printf("[%s] could not trim %s (pid %d): %s\n", t.c_str(),
                    proc.name.c_str(), proc.pid, a.result.message.c_str());
        if (!hinted) {
          std::printf("           %s\n", p.trim_note().c_str());
          hinted = true;
        }
      }
    }
    std::fflush(stdout);

    // Sleep in short slices so Ctrl+C stops promptly.
    const auto wake = std::chrono::steady_clock::now() +
                      std::chrono::duration<double>(c.interval_s);
    while (!g_stop && std::chrono::steady_clock::now() < wake) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  std::printf("\nStopped.\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> args(argv + 1, argv + argc);
  const ParseResult parsed = parse_args(args);
  if (!parsed.ok) {
    std::fprintf(stderr, "autoswap: %s\nRun 'autoswap help' for usage.\n",
                 parsed.error.c_str());
    return 2;
  }

  switch (parsed.command) {
    case Command::Help:
      std::fputs(usage_text().c_str(), stdout);
      return 0;
    case Command::Version:
      std::printf("autoswap %s\n", kVersion);
      return 0;
    default:
      break;
  }

  auto platform = make_platform();
  switch (parsed.command) {
    case Command::Check:
      return cmd_check(*platform, parsed.config, argc > 0 ? argv[0] : "autoswap");
    case Command::Status:
      return cmd_status(*platform, parsed.config);
    case Command::Trim:
      return cmd_trim(*platform, parsed.trim_pid);
    case Command::Run:
      return cmd_run(*platform, parsed.config);
    default:
      return 0;
  }
}

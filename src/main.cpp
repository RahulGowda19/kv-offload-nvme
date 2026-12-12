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
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "autoswap/config.h"
#include "autoswap/engine.h"
#include "autoswap/gate.h"
#include "autoswap/group.h"
#include "autoswap/platform.h"
#include "autoswap/policy.h"
#include "autoswap/power.h"
#include "autoswap/power_manager.h"
#include "autoswap/state.h"
#include "autoswap/sysinfo.h"

using namespace autoswap;

namespace {

volatile std::sig_atomic_t g_stop = 0;
volatile std::sig_atomic_t g_done = 0;  // apps are back to normal
void on_signal(int) { g_stop = 1; }

#if defined(_WIN32)
// Ctrl+C, closing the console window, logging off: stop, and give the loop
// a moment to put every app back to normal before Windows ends us.
BOOL WINAPI on_console_event(DWORD) {
  g_stop = 1;
  for (int i = 0; i < 40 && !g_done; ++i) Sleep(100);
  return TRUE;
}
#endif

void catch_stop_signals() {
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
#if defined(SIGHUP)
  std::signal(SIGHUP, on_signal);  // terminal closed
#endif
#if defined(_WIN32)
  SetConsoleCtrlHandler(on_console_event, TRUE);
#endif
}

void sleep_unless_stopped(double seconds) {
  const auto wake = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
  while (!g_stop && std::chrono::steady_clock::now() < wake) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

const char* source_label(PowerSource s) {
  switch (s) {
    case PowerSource::Charger: return "on charger";
    case PowerSource::Battery: return "on battery";
    case PowerSource::Unknown: break;
  }
  return "power source unknown";
}

// "eco", "full speed" and friends for one power event.
std::string event_verb(const PowerEvent& e) {
  if (e.applied) {
    switch (e.kind) {
      case ChangeKind::Eco: return "eco";
      case ChangeKind::EcoHot: return "cooler";
      case ChangeKind::Boost: return "boost";
      case ChangeKind::Freeze: return "frozen";
    }
  }
  switch (e.kind) {
    case ChangeKind::Eco:
    case ChangeKind::EcoHot: return "full speed";
    case ChangeKind::Boost: return "unboost";
    case ChangeKind::Freeze: return "thawed";
  }
  return "?";
}

// Prints power events, folding the many helper processes of one app
// ("chrome (14 processes)") into a single line. Apps the OS would not let
// autoswap change are listed only with -v; otherwise one line counts them.
void print_power_events(const std::vector<PowerEvent>& events, const std::string& t,
                        bool verbose = true) {
  using Key = std::tuple<std::string, std::string, bool, bool, std::string>;
  std::vector<Key> order;
  std::map<Key, std::vector<int>> pids;  // distinct processes per line
  for (const auto& e : events) {
    const Key k{event_verb(e), e.process.name, e.ok, e.dry_run, e.message};
    auto& list = pids[k];
    if (list.empty()) order.push_back(k);
    if (std::find(list.begin(), list.end(), e.process.pid) == list.end()) {
      list.push_back(e.process.pid);
    }
  }
  std::size_t skipped = 0;
  for (const auto& k : order) {
    const auto& [verb, name, ok, dry, message] = k;
    const auto& list = pids[k];
    if (!ok && !verbose) {
      skipped += list.size();
      continue;
    }
    const std::string who = list.size() == 1
                                ? name + " (pid " + std::to_string(list.front()) + ")"
                                : name + " (" + std::to_string(list.size()) + " processes)";
    if (!ok) {
      std::printf("[%s] could not set %s on %s: %s\n", t.c_str(), verb.c_str(), who.c_str(),
                  message.c_str());
    } else {
      std::printf("[%s] %s%-10s %s%s%s\n", t.c_str(), dry ? "would " : "", verb.c_str(),
                  who.c_str(), message.empty() ? "" : ": ", message.c_str());
    }
  }
  if (skipped > 0) {
    std::printf("[%s] left %zu app%s as %s (not allowed or not possible; -v shows why)\n",
                t.c_str(), skipped, skipped == 1 ? "" : "s", skipped == 1 ? "it was" : "they were");
  }
}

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
    std::printf("%s %-14s %s\n", level_tag(item.level), item.title.c_str(),
                item.detail.c_str());
    if (!item.fix.empty()) std::printf("       %-14s fix: %s\n", "", item.fix.c_str());
  }

  const bool needs_sudo = s.os == "Linux" && !s.has_permission;
  const std::string start = std::string(needs_sudo ? "sudo " : "") + self_path +
                            " run --profile " + c.profile;
  std::string will;
  if (s.foreground.available && s.eco.available) {
    will = "slow background apps when the machine is busy, hot or on battery";
  }
  const bool has_swap = s.swap_managed_by_os || s.memory.swap_total_bytes > 0;
  if (s.can_trim && has_swap) {
    will += std::string(will.empty() ? "" : ", and ") + "push idle apps to swap when RAM runs low";
  }
  if (will.empty()) will = "watch memory pressure";
  switch (a.readiness) {
    case Readiness::Ready:
      std::printf("\nResult: READY. autoswap will %s.\n", will.c_str());
      std::printf("Start:  %s\n", start.c_str());
      return 0;
    case Readiness::NeedsSetup:
      std::printf("\nResult: NOT READY YET. Fix the [FAIL] items above; until then autoswap "
                  "starts with what works%s%s.\n",
                  will.empty() ? "" : ": ", will.c_str());
      std::printf("Start:  %s\n", start.c_str());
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

// Power and heat: the resources autoswap reviews, and who uses CPU now.
void print_power_status(Platform& p, const Config& c, const std::vector<ProcessInfo>& before) {
  const CpuTimes cpu0 = p.cpu_times();
  ActivityTracker activity(c.active_cpu_percent);
  activity.observe(before, 0);
  std::this_thread::sleep_for(std::chrono::seconds(1));
  const auto procs = p.list_processes();
  activity.observe(procs, 1);
  const double cpu = cpu_percent_between(cpu0, p.cpu_times());
  const HeatLevel heat = p.heat_level();
  const PowerSource source = p.power_source();

  std::string why;
  if (cpu >= c.cpu_high_percent) why = "CPU busy";
  if (source == PowerSource::Battery) why += std::string(why.empty() ? "" : ", ") + "on battery";
  if (heat == HeatLevel::Warm || heat == HeatLevel::Hot) {
    why += std::string(why.empty() ? "" : ", ") + heat_label(heat);
  }
  std::printf("\nResources: CPU %.0f%% busy, heat %s, %s. ", cpu, heat_label(heat),
              source_label(source));
  const FeatureSupport front = p.support(Feature::Foreground);
  if (!front.available) {
    std::printf("Power mode is off: %s.\n", front.note.c_str());
    return;
  }
  if (why.empty()) {
    std::printf("Calm: power mode stays idle.\n");
  } else {
    std::printf("Power mode would act: %s.\n", why.c_str());
  }

  const int fg = p.foreground_pid();
  const auto group = foreground_group(procs, fg);
  PowerContext ctx;
  ctx.self_pid = p.self_pid();
  ctx.group = &group;
  std::vector<int> candidates;
  for (const auto& proc : procs) {
    if (power_verdict(proc, c, ctx) == PowerVerdict::Eligible) candidates.push_back(proc.pid);
  }
  BusyTracker busy;
  busy.observe(procs, p.busy_pids(candidates), 1);
  ctx.busy = &busy;
  ctx.now_s = 1;

  std::vector<ProcessInfo> users;
  for (const auto& proc : procs) {
    if (activity.cpu_percent(proc.pid) >= 0.5) users.push_back(proc);
  }
  std::sort(users.begin(), users.end(), [&](const ProcessInfo& a, const ProcessInfo& b) {
    return activity.cpu_percent(a.pid) > activity.cpu_percent(b.pid);
  });
  if (users.empty()) return;
  std::printf("\nUsing CPU now:\n%8s  %6s  %-32s  %s\n", "PID", "CPU", "POWER MODE", "NAME");
  for (std::size_t i = 0; i < users.size() && i < 12; ++i) {
    const auto& proc = users[i];
    std::printf("%8d  %5.0f%%  %-32s  %s\n", proc.pid, activity.cpu_percent(proc.pid),
                power_verdict_label(power_verdict(proc, c, ctx)), proc.name.c_str());
  }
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
  print_power_status(p, c, procs);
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

int cmd_power(Platform& p, int seconds) {
  catch_stop_signals();
  std::printf("Measuring for %d s, one reading a second (Ctrl+C stops early)...\n", seconds);
  std::fflush(stdout);
  double sum_sys = 0, peak_sys = -1, sum_cpu = 0, peak_temp = -1;
  int n_sys = 0, n_cpu = 0;
  PowerReading last;
  for (int i = 0; i < seconds && !g_stop; ++i) {
    last = p.power_reading();
    if (last.system_watts >= 0) {
      sum_sys += last.system_watts;
      peak_sys = std::max(peak_sys, last.system_watts);
      ++n_sys;
    }
    if (last.cpu_watts >= 0) {
      sum_cpu += last.cpu_watts;
      ++n_cpu;
    }
    peak_temp = std::max(peak_temp, last.temp_c);
    sleep_unless_stopped(1.0);
  }
  const FeatureSupport meter = p.support(Feature::PowerMeter);
  if (n_sys > 0) {
    std::printf("Whole machine: avg %.1f W, peak %.1f W\n", sum_sys / n_sys, peak_sys);
  } else {
    std::printf("Whole machine: not available here (%s)\n",
                meter.available ? "it reads only while on battery" : meter.note.c_str());
  }
  if (n_cpu > 0) {
    std::printf("CPU package:   avg %.1f W\n", sum_cpu / n_cpu);
  } else {
    std::printf("CPU package:   not available here\n");
  }
  std::printf("Heat:          %s\n", heat_label(last.heat));
  if (peak_temp >= 0) {
    std::printf("Temperature:   %.0f C (peak)\n", peak_temp);
  } else {
    std::printf("Temperature:   not available here\n");
  }
  std::printf("Power:         %s\n", source_label(last.source));
  return 0;
}

int cmd_reset(Platform& p) {
  const StateStore store(default_state_path());
  InstanceLock lock(store.path());
  if (!lock.acquire()) {
    std::fprintf(stderr,
                 "autoswap is running; it puts every app back to normal when it stops. "
                 "Stop it first (Ctrl+C).\n");
    return 1;
  }
  const RestoreOutcome out = restore_saved(p, store);
  for (const auto& m : out.messages) std::printf("%s\n", m.c_str());
  if (out.restored == 0 && out.failed == 0) {
    std::printf("Nothing to put back.\n");
  } else {
    std::printf("Put %d app change%s back to normal.\n", out.restored,
                out.restored == 1 ? "" : "s");
  }
  return out.failed == 0 ? 0 : 1;
}

// Runs detached next to `autoswap run`: waits for it to exit, however it
// exits, then undoes anything it left behind.
int cmd_guard(Platform& p, int pid, const std::string& state_path) {
  std::signal(SIGINT, SIG_IGN);
  std::signal(SIGTERM, SIG_IGN);  // the main process restores on SIGTERM itself
#if defined(SIGHUP)
  std::signal(SIGHUP, SIG_IGN);
#endif
  p.lower_own_priority();
  if (!p.wait_for_exit(pid)) return 1;
  const StateStore store(state_path);
  restore_saved(p, store);
  return 0;
}

int cmd_run(Platform& p, const Config& c) {
  // One copy at a time: a second one would undo the first one's changes and
  // overwrite its crash record.
  const StateStore store(default_state_path());
  InstanceLock lock(store.path());
  if (!lock.acquire()) {
    std::fprintf(stderr, "autoswap is already running; stop that one first.\n");
    return 1;
  }
  catch_stop_signals();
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

  // Power and heat mode.
  const RestoreOutcome leftover = restore_saved(p, store);
  if (leftover.restored > 0) {
    std::printf("Put %d app change%s back to normal after an earlier stop.\n",
                leftover.restored, leftover.restored == 1 ? "" : "s");
  }
  const FeatureSupport front = p.support(Feature::Foreground);
  const bool power_on = (c.eco || c.boost || c.freeze) && front.available;
  if (!front.available) {
    std::printf("Power mode: off (%s).\n", front.note.c_str());
  } else {
    std::printf("Power mode: eco %s, boost %s, freeze %s; acts when CPU is %.0f%%+ busy, the "
                "machine is warm or hot, or on battery%s.\n",
                c.eco && p.support(Feature::Eco).available ? "on" : "off",
                c.boost && p.support(Feature::Boost).available ? "on" : "off",
                c.freeze && p.support(Feature::Freeze).available ? "on" : "off",
                c.cpu_high_percent, c.always ? " (--always: acting now)" : "");
    if (power_on && !c.dry_run) {
      const std::string exe = p.self_exe_path();
      if (exe.empty() ||
          !p.spawn_detached({exe, "guard", std::to_string(p.self_pid()), store.path()})) {
        std::printf("Warning: could not start the guard process; if autoswap is killed, run "
                    "'autoswap reset'.\n");
      }
    }
  }
  std::printf("Press Ctrl+C to stop.\n\n");
  std::fflush(stdout);

  Engine engine(p, c);
  PowerManager power(p, c, &store);
  bool hinted = false;
  const auto start = std::chrono::steady_clock::now();
  double next_scan = 0;
  while (!g_stop) {
    const double now =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
            .count();
    if (now < next_scan) {
      // Between scans only the app in front is checked, so switching to a
      // slowed or frozen app gives it full speed within a quarter second.
      if (power_on && power.needs_foreground_watch()) {
        const auto events = power.foreground_tick(p.foreground_pid(), now);
        print_power_events(events, clock_now(), c.verbose);
        if (!events.empty()) std::fflush(stdout);
      }
      sleep_unless_stopped(std::min(c.foreground_poll_s, next_scan - now));
      continue;
    }
    next_scan = now + c.interval_s;
    const auto r = engine.run_cycle(now);
    const std::string t = clock_now();
    if (power_on) {
      const PowerReport pr = power.scan(engine.last_processes(), engine.activity(), now);
      if (pr.gate_changed) {
        if (pr.gate_open) {
          std::printf("[%s] Power mode on: %s\n", t.c_str(), pr.gate_reason.c_str());
        } else {
          std::printf("[%s] Power mode off: calm\n", t.c_str());
        }
      }
      print_power_events(pr.events, t, c.verbose);
    }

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
  }
  const auto undone = power.restore_all("autoswap stopped");
  store.clear();
  g_done = 1;
  std::printf("\n");
  print_power_events(undone, clock_now());
  std::printf("Stopped.\n");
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
    case Command::Power:
      return cmd_power(*platform, parsed.power_seconds);
    case Command::Reset:
      return cmd_reset(*platform);
    case Command::Guard:
      return cmd_guard(*platform, parsed.guard_pid, parsed.guard_state_path);
    default:
      return 0;
  }
}

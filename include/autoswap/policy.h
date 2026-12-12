#pragma once

// Pure decision logic: no OS calls here, so all of it is unit tested.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/types.h"

namespace autoswap {

// Case-insensitive; ignores a trailing ".exe" on either side. A trailing
// "*" in the pattern matches any ending ("chrome*"). When the OS cut the
// process name short (name_truncated), a pattern that starts with the short
// name also matches.
bool name_matches(const std::string& process_name, bool name_truncated,
                  const std::string& pattern);

// Processes autoswap never trims on any OS: kernel, desktop shell, window
// compositor, audio. Trimming these is what makes a whole machine stutter.
const std::vector<std::string>& system_process_names();

// Hysteresis so trimming does not flap on and off: starts once RAM use
// reaches the high mark, keeps going until it falls to the low mark.
class PressureGate {
 public:
  PressureGate(double high_percent, double low_percent);
  // Feeds the current RAM use; returns true while trimming should happen.
  bool update(double used_percent);
  bool active() const { return active_; }

 private:
  double high_;
  double low_;
  bool active_ = false;
};

// Learns how long each process has been idle from its CPU time between
// checks. A process seen for the first time counts as active, so nothing is
// trimmed until it has proven idle.
class ActivityTracker {
 public:
  explicit ActivityTracker(double active_cpu_percent);
  // Records a new sample; forgets processes that are no longer running.
  void observe(const std::vector<ProcessInfo>& procs, double now_s);
  // Seconds since the process last used CPU; 0 if it was never seen.
  double idle_seconds(int pid, double now_s) const;
  // CPU use (percent of one core) between the last two samples; 0 if unknown.
  double cpu_percent(int pid) const;

 private:
  struct Entry {
    std::string name;
    std::uint64_t start_time = 0;
    std::uint64_t cpu_ms = 0;
    double seen_s = 0;
    double last_active_s = 0;
    double cpu_percent = 0;
  };
  double active_cpu_percent_;
  std::unordered_map<int, Entry> entries_;
};

enum class Verdict {
  Candidate,
  Self,
  Foreground,
  System,
  Protected,
  TooSmall,
  CoolingDown,
  RecentlyActive,
};

const char* verdict_label(Verdict v);

struct SelectionContext {
  int self_pid = -1;
  int foreground_pid = -1;  // -1 when the OS cannot tell
  double now_s = 0;
  // Null means idle time is unknown and the activity check is skipped.
  const ActivityTracker* tracker = nullptr;
  // pid -> time of the last trim; null means no cooldown tracking.
  const std::unordered_map<int, double>* last_trim_s = nullptr;
};

Verdict classify(const ProcessInfo& proc, const Config& cfg,
                 const SelectionContext& ctx);

// Picks idle background processes, largest first, until their combined RSS
// covers bytes_needed or max_per_cycle is reached.
std::vector<ProcessInfo> select_victims(const std::vector<ProcessInfo>& procs,
                                        const Config& cfg,
                                        const SelectionContext& ctx,
                                        std::uint64_t bytes_needed);

}  // namespace autoswap

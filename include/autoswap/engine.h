#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/platform.h"
#include "autoswap/policy.h"
#include "autoswap/types.h"

namespace autoswap {

struct TrimAction {
  ProcessInfo process;
  bool dry_run = false;
  TrimResult result;  // empty when dry_run
};

struct CycleReport {
  MemoryStatus memory;
  bool trimming = false;       // pressure gate state after this check
  bool state_changed = false;  // gate switched on or off in this check
  bool trim_supported = true;
  std::uint64_t bytes_needed = 0;  // RAM to free to reach the low mark
  std::vector<TrimAction> actions;
};

// One check of the background loop: read memory, learn idle times, and
// trim idle background apps while RAM is under pressure.
class Engine {
 public:
  Engine(Platform& platform, Config cfg);
  CycleReport run_cycle(double now_s);
  const Config& config() const { return cfg_; }
  const ActivityTracker& activity() const { return tracker_; }
  // The processes seen by the last run_cycle.
  const std::vector<ProcessInfo>& last_processes() const { return procs_; }

 private:
  Platform& platform_;
  Config cfg_;
  PressureGate gate_;
  ActivityTracker tracker_;
  std::unordered_map<int, double> last_trim_s_;
  std::vector<ProcessInfo> procs_;
};

}  // namespace autoswap

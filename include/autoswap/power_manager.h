#pragma once

// Power and heat mode: reviews CPU, heat and the power source each scan and,
// only while they call for it, slows background apps (eco), raises the app in
// use (boost), slows background harder when hot, and optionally freezes
// long-idle apps. Every change is undone when the machine calms down, when
// the user switches to that app, and when autoswap stops.

#include <cstdint>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/gate.h"
#include "autoswap/platform.h"
#include "autoswap/policy.h"
#include "autoswap/power.h"
#include "autoswap/state.h"

namespace autoswap {

struct PowerEvent {
  ProcessInfo process;
  ChangeKind kind = ChangeKind::Eco;
  bool applied = true;   // false: this change was undone
  bool ok = true;
  bool dry_run = false;
  std::string message;   // why it was undone, or the OS error
};

struct PowerReport {
  bool gate_open = false;
  bool gate_changed = false;
  std::string gate_reason;
  HeatLevel heat = HeatLevel::Unknown;
  double cpu_percent = 0;
  PowerSource source = PowerSource::Unknown;
  bool foreground_known = false;
  std::vector<PowerEvent> events;
};

class PowerManager {
 public:
  // store may be null (no crash-safety file).
  PowerManager(Platform& platform, const Config& cfg, const StateStore* store);

  // One full scan, every interval_s, with the processes and CPU activity the
  // Engine just read.
  PowerReport scan(const std::vector<ProcessInfo>& procs,
                   const ActivityTracker& activity, double now_s);
  // Called every foreground_poll_s when the app in front changed: the new
  // app gets full speed at once instead of at the next scan.
  std::vector<PowerEvent> foreground_tick(int fg_pid, double now_s);
  // Undoes every change, newest first.
  std::vector<PowerEvent> restore_all(const std::string& why = "stopping");

  const std::vector<Change>& changes() const { return changes_; }
  // True while the gate is open or any change is in place: only then does
  // the app in front need watching between scans.
  bool needs_foreground_watch() const { return was_open_ || !changes_.empty(); }

 private:
  bool has(int pid, ChangeKind kind) const;
  // Records children started after their parent was slowed or boosted: the
  // OS passed the change on to them, so they must be put back too.
  void adopt_children(const std::vector<ProcessInfo>& procs);
  std::vector<PowerEvent> undo_all(const std::string& why);
  void apply(const ProcessInfo& p, ChangeKind kind, std::vector<PowerEvent>& ev);
  void undo(int pid, ChangeKind kind, const std::string& why,
            std::vector<PowerEvent>& ev);
  void undo_slowdowns(int pid, const std::string& why, std::vector<PowerEvent>& ev);
  void boost_group(std::vector<PowerEvent>& ev);
  void save();
  bool boostable(const ProcessInfo& p) const;

  Platform& platform_;
  Config cfg_;
  const StateStore* store_;
  bool fg_ok_, eco_ok_, hot_ok_, boost_ok_, freeze_ok_, heat_ok_, busy_ok_;

  ResourceGate gate_;
  HeatSmoother heat_;
  HeatLevel heat_level_ = HeatLevel::Unknown;
  BusyTracker busy_;
  CpuTimes last_cpu_;
  bool have_cpu_ = false;
  bool was_open_ = false;

  std::vector<Change> changes_;
  std::set<std::pair<int, std::uint64_t>> refused_;  // eco refused: leave the app alone
  std::set<std::tuple<int, std::uint64_t, ChangeKind>> refused_kinds_;  // do not retry
  std::vector<ProcessInfo> procs_;   // from the last scan
  std::unordered_set<int> group_;    // the app in use and its helpers
  int last_fg_ = kForegroundUnknown;
  bool dirty_ = false;
};

}  // namespace autoswap

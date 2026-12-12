#pragma once

// Stands in for the OS in unit tests: memory, processes and power readings
// are set by the test, and every trim, apply and restore is recorded instead
// of touching real processes.

#include <map>
#include <set>
#include <string>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/platform.h"

namespace autoswap {

class FakePlatform : public Platform {
 public:
  MemoryStatus mem;
  std::vector<ProcessInfo> procs;
  int fg = -1;
  int self = 1;
  bool supports_trim = true;
  std::vector<int> trimmed;

  std::map<Feature, FeatureSupport> features;
  CpuTimes cpu;
  PowerSource source = PowerSource::Charger;
  HeatLevel heat = HeatLevel::Normal;
  std::vector<int> busy;
  std::set<int> refuse;  // apply() fails for these pids
  std::vector<Change> applied;
  std::vector<Change> restored;
  std::uint64_t now = 0;    // now_stamp()
  bool scope_undo = false;  // changes outlive their process (like Linux scopes)

  // Turns every power feature on.
  void support_everything() {
    for (Feature f : {Feature::Foreground, Feature::Eco, Feature::HotLimit, Feature::Boost,
                      Feature::Freeze, Feature::Heat, Feature::PowerMeter,
                      Feature::Busy}) {
      features[f] = {true, ""};
    }
  }

  std::string name() const override { return "fake"; }
  bool can_trim() const override { return supports_trim; }
  std::string trim_note() const override { return "fake"; }
  MemoryStatus memory_status() override { return mem; }
  std::vector<ProcessInfo> list_processes() override { return procs; }
  int foreground_pid() override { return fg; }
  int self_pid() override { return self; }
  TrimResult trim(int pid) override {
    trimmed.push_back(pid);
    TrimResult r;
    r.ok = true;
    for (const auto& p : procs) {
      if (p.pid == pid) r.bytes_before = p.rss_bytes;
    }
    r.bytes_after = r.bytes_before / 10;
    return r;
  }
  void lower_own_priority() override {}
  SystemReport system_report() override { return {}; }

  FeatureSupport support(Feature f) override {
    const auto it = features.find(f);
    return it == features.end() ? FeatureSupport{false, "fake: off"}
                                : it->second;
  }
  CpuTimes cpu_times() override { return cpu; }
  PowerSource power_source() override { return source; }
  HeatLevel heat_level() override { return heat; }
  std::vector<int> busy_pids(const std::vector<int>&) override { return busy; }
  bool apply(const ProcessInfo& p, ChangeKind, Change& out,
             std::string& error) override {
    if (refuse.count(p.pid)) {
      error = "refused";
      return false;
    }
    out.undo = "fake";
    applied.push_back(out);
    return true;
  }
  bool restore(const Change& c, std::string&) override {
    restored.push_back(c);
    return true;
  }
  std::uint64_t now_stamp() override { return now; }
  bool outlives_process(const Change&) override { return scope_undo; }
  std::uint64_t start_time_of(int pid) override {
    for (const auto& p : procs) {
      if (p.pid == pid) return p.start_time;
    }
    return 0;
  }
};

inline ProcessInfo proc(int pid, const char* name, std::uint64_t rss_mb) {
  ProcessInfo p;
  p.pid = pid;
  p.name = name;
  p.rss_bytes = rss_mb * kMiB;
  p.cpu_time_ms = 5000;  // flat between checks = idle
  p.ppid = 1;
  p.start_time = 1000 + static_cast<std::uint64_t>(pid);
  return p;
}

inline MemoryStatus ram_used_percent(double percent) {
  MemoryStatus m;
  m.total_bytes = 16 * kGiB;
  m.available_bytes = static_cast<std::uint64_t>(
      static_cast<double>(m.total_bytes) * (100.0 - percent) / 100.0);
  m.swap_total_bytes = 8 * kGiB;
  return m;
}

inline Config engine_config() {
  Config c;
  c.high_percent = 85;
  c.low_percent = 75;
  c.idle_s = 30;
  c.cooldown_s = 120;
  c.max_per_cycle = 2;
  c.min_rss_bytes = 50 * kMiB;
  return c;
}

}  // namespace autoswap

#pragma once

// The only OS-specific part of autoswap. One implementation per OS lives in
// src/platform/{linux,windows,macos}.cpp; each file compiles to nothing on
// the other systems, so every build can list all three.

#include <memory>
#include <string>
#include <vector>

#include "autoswap/sysinfo.h"
#include "autoswap/types.h"

namespace autoswap {

enum class Feature { Foreground, Eco, HotLimit, Boost, Freeze, Heat, PowerMeter, Busy };

// foreground_pid() results that are not a process id.
inline constexpr int kForegroundUnknown = -1;
// Windows: the front window is a "not responding" ghost of a frozen app.
inline constexpr int kForegroundGhost = -2;

class Platform {
 public:
  virtual ~Platform() = default;

  virtual std::string name() const = 0;
  // False where the OS does not let one program page out another (macOS).
  virtual bool can_trim() const = 0;
  // What trimming needs on this OS, or why it is unavailable.
  virtual std::string trim_note() const = 0;

  virtual MemoryStatus memory_status() = 0;
  virtual std::vector<ProcessInfo> list_processes() = 0;
  // The app the user is looking at; -1 when the OS cannot tell.
  virtual int foreground_pid() = 0;
  virtual int self_pid() = 0;
  // Moves the process's memory out of RAM into swap / the pagefile.
  virtual TrimResult trim(int pid) = 0;
  // Runs autoswap itself at low CPU and disk priority.
  virtual void lower_own_priority() = 0;
  // OS, hardware, swap and permissions, for `autoswap check`.
  virtual SystemReport system_report() = 0;

  // ---- power and heat; the defaults mean "not supported here" -------------

  virtual FeatureSupport support(Feature) {
    return {false, "not supported here"};
  }
  virtual CpuTimes cpu_times() { return {}; }
  virtual PowerSource power_source() { return PowerSource::Unknown; }
  virtual HeatLevel heat_level() { return HeatLevel::Unknown; }
  virtual PowerReading power_reading() { return {}; }
  // Of `candidates`, the ones making sound or using the mic or camera now.
  virtual std::vector<int> busy_pids(const std::vector<int>& /*candidates*/) {
    return {};
  }
  // Applies `kind` to p. The caller fills `out` except `undo`, which the
  // platform fills with what restore() needs.
  virtual bool apply(const ProcessInfo& /*p*/, ChangeKind /*kind*/,
                     Change& /*out*/, std::string& error) {
    error = "not supported here";
    return false;
  }
  // Undoes c. True when undone, or when the process is gone.
  virtual bool restore(const Change& /*c*/, std::string& error) {
    error = "not supported here";
    return false;
  }
  // The process's start_time, or 0 when it is gone.
  virtual std::uint64_t start_time_of(int /*pid*/) { return 0; }
  // Now, in start_time units; 0 when unknown.
  virtual std::uint64_t now_stamp() { return 0; }
  // True when the change lives on beyond its process (a Linux app scope):
  // it must still be undone after the process exits.
  virtual bool outlives_process(const Change& /*c*/) { return false; }
  // Blocks until the process exits. False when the OS cannot wait on it.
  virtual bool wait_for_exit(int /*pid*/) { return false; }
  virtual std::string self_exe_path() { return {}; }
  // Starts argv[0] with argv, detached from this process and its terminal.
  virtual bool spawn_detached(const std::vector<std::string>& /*argv*/) {
    return false;
  }
};

std::unique_ptr<Platform> make_platform();

// Copies the platform's power feature support into a check report.
inline void fill_features(Platform& p, SystemReport& r) {
  r.foreground = p.support(Feature::Foreground);
  r.eco = p.support(Feature::Eco);
  r.boost = p.support(Feature::Boost);
  r.freeze = p.support(Feature::Freeze);
  r.heat = p.support(Feature::Heat);
  r.power_meter = p.support(Feature::PowerMeter);
}

}  // namespace autoswap

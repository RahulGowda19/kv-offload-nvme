#pragma once

// Who eco mode, heat guard and freeze may touch. Pure, so unit tested on
// every OS; the PowerManager applies these verdicts through the Platform.

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "autoswap/config.h"
#include "autoswap/types.h"

namespace autoswap {

// Calls, music and recording apps, plus Apple's own services (Safari's web
// pages run as com.apple.WebKit.*): never slowed or frozen.
const std::vector<std::string>& keep_full_speed_names();

// Remembers which apps were recently making sound, using the mic or camera,
// or reading/writing fast (a download). An app stays busy for linger_s after
// the last sign, so a pause between songs does not slow it down.
class BusyTracker {
 public:
  explicit BusyTracker(double linger_s = 30, double io_bytes_per_s = 1e6);
  void observe(const std::vector<ProcessInfo>& procs,
               const std::vector<int>& busy_now, double now_s);
  bool busy(int pid, double now_s) const;

 private:
  struct Entry {
    std::string name;
    std::uint64_t start_time = 0;
    std::uint64_t io_bytes = 0;
    double seen_s = 0;
    double last_busy_s = -1e300;
  };
  double linger_s_;
  double io_bytes_per_s_;
  std::unordered_map<int, Entry> entries_;
};

enum class PowerVerdict {
  Eligible,
  Self,           // autoswap or its guard
  Foreground,     // the app in use or one of its helpers
  System,
  NotOwn,         // another user's process
  Protected,      // --protect or the profile's list
  KeepFullSpeed,  // calls, music, recording
  Refused,        // the OS refused an earlier change
  Busy,           // sound, mic, camera or download right now
};

const char* power_verdict_label(PowerVerdict v);

// What the whole machine uses, from a laptop's power controller: the
// charger's input, minus what goes into the battery, plus what comes out of
// it (a laptop can draw more than its charger gives). battery_ma is positive
// while charging, negative while discharging. -1 when there is no reading.
double whole_machine_watts(double charger_in_mw, double battery_mv, double battery_ma);

struct PowerContext {
  int self_pid = -1;
  const std::unordered_set<int>* group = nullptr;
  const BusyTracker* busy = nullptr;
  const std::set<std::pair<int, std::uint64_t>>* refused = nullptr;
  // Every process of an app that is busy (one of its processes plays sound,
  // uses the mic or camera, or downloads): the whole app stays at full speed.
  const std::unordered_set<int>* busy_set = nullptr;
  double now_s = 0;
};

// Checked in the order of the PowerVerdict values.
PowerVerdict power_verdict(const ProcessInfo& p, const Config& cfg,
                           const PowerContext& ctx);

}  // namespace autoswap

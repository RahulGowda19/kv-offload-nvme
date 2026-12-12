#pragma once

// The resource gate: autoswap reviews CPU use, heat and the power source on
// every scan and only slows, boosts or freezes apps while they call for it.
// Everything here is pure, so it is unit tested on every OS.

#include <string>

#include "autoswap/types.h"

namespace autoswap {

// Share of CPU time spent busy between two samples, 0..100.
double cpu_percent_between(const CpuTimes& before, const CpuTimes& after);

const char* heat_label(HeatLevel h);  // "unknown", "normal", "warm", "hot"

// Linux sensors: Warm from 20 C below the critical point, Hot from 10 C
// below it. A critical point of 0 or less means 100 C. A negative
// temperature means no reading.
HeatLevel heat_from_temperature(double temp_c, double critical_c);

// macOS thermal pressure: 0 nominal, 1 moderate, 2 heavy, 3+ worse.
HeatLevel heat_from_pressure(int level);

// Windows has no public temperature API. A CPU running below 80% of its top
// clock for 3 samples in a row while more than half busy is slowing itself
// down to cool off.
class ClockThrottleDetector {
 public:
  HeatLevel update(double current_mhz, double max_mhz, double cpu_percent);

 private:
  int streak_ = 0;
};

// Heat goes up at once but only comes down after it has stayed lower for
// step_down_s, so a short dip does not undo the heat guard.
class HeatSmoother {
 public:
  explicit HeatSmoother(double step_down_s = 30);
  HeatLevel update(HeatLevel raw, double now_s);

 private:
  double step_down_s_;
  HeatLevel level_ = HeatLevel::Unknown;
  double lower_since_s_ = -1;
};

struct GateInput {
  double cpu_percent = 0;
  HeatLevel heat = HeatLevel::Unknown;
  PowerSource source = PowerSource::Unknown;
};

// Opens when the CPU is at or above cpu_high for 2 scans in a row, when the
// machine is warm or hot, or when it runs on battery. Closes after calm_s of
// CPU below cpu_low, normal heat and the charger.
class ResourceGate {
 public:
  ResourceGate(double cpu_high_percent, double cpu_low_percent,
               double calm_s = 30);
  bool update(const GateInput& in, double now_s);
  bool open() const { return open_; }
  // Why the gate is open ("CPU 82% busy, warm"), or "calm".
  const std::string& reason() const { return reason_; }

 private:
  double cpu_high_;
  double cpu_low_;
  double calm_s_;
  bool open_ = false;
  int busy_streak_ = 0;
  double calm_since_s_ = -1;
  std::string reason_ = "calm";
};

}  // namespace autoswap

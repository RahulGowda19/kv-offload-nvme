#include "autoswap/gate.h"

#include <cmath>

namespace autoswap {

double cpu_percent_between(const CpuTimes& before, const CpuTimes& after) {
  if (after.total <= before.total) return 0.0;
  const double total = static_cast<double>(after.total - before.total);
  const double busy = after.busy > before.busy
                          ? static_cast<double>(after.busy - before.busy)
                          : 0.0;
  const double percent = 100.0 * busy / total;
  return percent > 100.0 ? 100.0 : percent;
}

const char* heat_label(HeatLevel h) {
  switch (h) {
    case HeatLevel::Unknown: return "unknown";
    case HeatLevel::Normal: return "normal";
    case HeatLevel::Warm: return "warm";
    case HeatLevel::Hot: return "hot";
  }
  return "unknown";
}

HeatLevel heat_from_temperature(double temp_c, double critical_c) {
  if (temp_c < 0) return HeatLevel::Unknown;
  const double critical = critical_c > 0 ? critical_c : 100.0;
  if (temp_c >= critical - 10) return HeatLevel::Hot;
  if (temp_c >= critical - 20) return HeatLevel::Warm;
  return HeatLevel::Normal;
}

HeatLevel heat_from_pressure(int level) {
  if (level < 0) return HeatLevel::Unknown;
  if (level == 0) return HeatLevel::Normal;
  if (level == 1) return HeatLevel::Warm;
  return HeatLevel::Hot;
}

HeatLevel ClockThrottleDetector::update(double current_mhz, double max_mhz,
                                        double cpu_percent) {
  if (max_mhz <= 0) {
    streak_ = 0;
    return HeatLevel::Unknown;
  }
  const bool slow = current_mhz < 0.8 * max_mhz && cpu_percent > 50.0;
  streak_ = slow ? streak_ + 1 : 0;
  return streak_ >= 3 ? HeatLevel::Hot : HeatLevel::Normal;
}

HeatSmoother::HeatSmoother(double step_down_s) : step_down_s_(step_down_s) {}

HeatLevel HeatSmoother::update(HeatLevel raw, double now_s) {
  if (raw >= level_) {
    level_ = raw;
    lower_since_s_ = -1;
  } else {
    if (lower_since_s_ < 0) lower_since_s_ = now_s;
    if (now_s - lower_since_s_ >= step_down_s_) {
      level_ = raw;
      lower_since_s_ = -1;
    }
  }
  return level_;
}

ResourceGate::ResourceGate(double cpu_high_percent, double cpu_low_percent,
                           double calm_s)
    : cpu_high_(cpu_high_percent), cpu_low_(cpu_low_percent), calm_s_(calm_s) {}

bool ResourceGate::update(const GateInput& in, double now_s) {
  busy_streak_ = in.cpu_percent >= cpu_high_ ? busy_streak_ + 1 : 0;

  std::string why;
  auto add = [&why](const std::string& part) {
    if (!why.empty()) why += ", ";
    why += part;
  };
  if (busy_streak_ >= 2) {
    add("CPU " + std::to_string(std::lround(in.cpu_percent)) + "% busy");
  }
  if (in.source == PowerSource::Battery) add("on battery");
  if (in.heat == HeatLevel::Warm || in.heat == HeatLevel::Hot) {
    add(heat_label(in.heat));
  }

  if (!why.empty()) {
    open_ = true;
    calm_since_s_ = -1;
    reason_ = why;
    return open_;
  }
  if (!open_) {
    reason_ = "calm";
    return open_;
  }
  // Open, and nothing calls for it now: close only after calm_s of calm.
  if (in.cpu_percent < cpu_low_) {
    if (calm_since_s_ < 0) calm_since_s_ = now_s;
    if (now_s - calm_since_s_ >= calm_s_) {
      open_ = false;
      calm_since_s_ = -1;
      reason_ = "calm";
    }
  } else {
    calm_since_s_ = -1;  // between the marks: hold
  }
  return open_;
}

}  // namespace autoswap

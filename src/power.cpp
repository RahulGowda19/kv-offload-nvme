#include "autoswap/power.h"

#include <algorithm>
#include <unordered_set>

#include "autoswap/policy.h"

namespace autoswap {

namespace {

bool matches_any(const ProcessInfo& p, const std::vector<std::string>& names) {
  return std::any_of(names.begin(), names.end(), [&](const std::string& n) {
    return name_matches(p.name, p.name_truncated, n);
  });
}

}  // namespace

const std::vector<std::string>& keep_full_speed_names() {
  static const std::vector<std::string> names = {
      "zoom",    "zoom.us", "teams",     "ms-teams", "msteams",
      "discord", "skype",   "slack",     "obs",      "obs64",
      "spotify", "music",   "vlc",       "mpv",      "iina",
      "foobar2000", "audacious", "rhythmbox", "com.apple.*",
  };
  return names;
}

BusyTracker::BusyTracker(double linger_s, double io_bytes_per_s)
    : linger_s_(linger_s), io_bytes_per_s_(io_bytes_per_s) {}

void BusyTracker::observe(const std::vector<ProcessInfo>& procs,
                          const std::vector<int>& busy_now, double now_s) {
  const std::unordered_set<int> now(busy_now.begin(), busy_now.end());
  std::unordered_map<int, Entry> next;
  next.reserve(procs.size());
  for (const auto& p : procs) {
    Entry e;
    const auto it = entries_.find(p.pid);
    const bool same = it != entries_.end() && it->second.name == p.name &&
                      it->second.start_time == p.start_time;
    if (same) {
      e = it->second;
      const double dt = now_s - e.seen_s;
      if (dt > 0 && p.io_bytes > e.io_bytes &&
          static_cast<double>(p.io_bytes - e.io_bytes) / dt > io_bytes_per_s_) {
        e.last_busy_s = now_s;
      }
    } else {
      e.name = p.name;
      e.start_time = p.start_time;
    }
    if (now.count(p.pid)) e.last_busy_s = now_s;
    e.io_bytes = p.io_bytes;
    e.seen_s = now_s;
    next[p.pid] = e;
  }
  entries_.swap(next);
}

bool BusyTracker::busy(int pid, double now_s) const {
  const auto it = entries_.find(pid);
  return it != entries_.end() && now_s - it->second.last_busy_s < linger_s_;
}

double whole_machine_watts(double charger_in_mw, double battery_mv, double battery_ma) {
  const double battery_w = battery_mv * battery_ma / 1e6;  // + into the battery
  if (charger_in_mw > 0) {
    const double w = charger_in_mw / 1000.0 - battery_w;
    return w > 0 ? w : -1;  // samples out of step: no reading rather than nonsense
  }
  if (battery_ma < 0) return -battery_w;
  return -1;
}

const char* power_verdict_label(PowerVerdict v) {
  switch (v) {
    case PowerVerdict::Eligible: return "can slow";
    case PowerVerdict::Self: return "autoswap";
    case PowerVerdict::Foreground: return "app in use";
    case PowerVerdict::System: return "system";
    case PowerVerdict::NotOwn: return "another user's";
    case PowerVerdict::Protected: return "protected";
    case PowerVerdict::KeepFullSpeed: return "calls, music or recording";
    case PowerVerdict::Refused: return "OS refused";
    case PowerVerdict::Busy: return "busy (sound, camera or download)";
  }
  return "?";
}

PowerVerdict power_verdict(const ProcessInfo& p, const Config& cfg,
                           const PowerContext& ctx) {
  if (p.pid == ctx.self_pid || name_matches(p.name, p.name_truncated, "autoswap")) {
    return PowerVerdict::Self;
  }
  if (ctx.group && ctx.group->count(p.pid)) return PowerVerdict::Foreground;
  if (p.pid <= 1 || p.os_process || matches_any(p, system_process_names())) {
    return PowerVerdict::System;
  }
  if (!p.own) return PowerVerdict::NotOwn;
  if (matches_any(p, cfg.protected_names)) return PowerVerdict::Protected;
  if (matches_any(p, keep_full_speed_names())) {
    return PowerVerdict::KeepFullSpeed;
  }
  if (ctx.refused && ctx.refused->count({p.pid, p.start_time})) {
    return PowerVerdict::Refused;
  }
  if (ctx.busy && ctx.busy->busy(p.pid, ctx.now_s)) return PowerVerdict::Busy;
  if (ctx.busy_set && ctx.busy_set->count(p.pid)) return PowerVerdict::Busy;
  return PowerVerdict::Eligible;
}

}  // namespace autoswap

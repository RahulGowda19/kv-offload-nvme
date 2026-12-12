#include "autoswap/policy.h"

#include <algorithm>
#include <cctype>

namespace autoswap {

namespace {

std::string normalize(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
  const std::string exe = ".exe";
  if (out.size() > exe.size() &&
      out.compare(out.size() - exe.size(), exe.size(), exe) == 0) {
    out.resize(out.size() - exe.size());
  }
  return out;
}

bool matches_any(const ProcessInfo& p, const std::vector<std::string>& names) {
  return std::any_of(names.begin(), names.end(), [&](const std::string& n) {
    return name_matches(p.name, p.name_truncated, n);
  });
}

}  // namespace

bool name_matches(const std::string& process_name, bool name_truncated,
                  const std::string& pattern) {
  const std::string name = normalize(process_name);
  std::string pat = normalize(pattern);
  if (!pat.empty() && pat.back() == '*') {
    pat.pop_back();
    // "chrome*" matches every name that starts with "chrome"; a bare "*"
    // matches nothing, so a typo cannot protect every app.
    return !pat.empty() && name.compare(0, pat.size(), pat) == 0;
  }
  if (name.empty() || pat.empty()) return false;
  if (name == pat) return true;
  return name_truncated && pat.size() > name.size() &&
         pat.compare(0, name.size(), name) == 0;
}

const std::vector<std::string>& system_process_names() {
  static const std::vector<std::string> names = {
      // Windows
      "system", "[system process]", "system idle process", "registry",
      "memory compression", "smss", "csrss", "wininit", "winlogon",
      "services", "lsass", "svchost", "dwm", "explorer", "audiodg",
      "fontdrvhost", "sihost", "ctfmon", "textinputhost",
      "startmenuexperiencehost", "shellexperiencehost",
      // Linux
      "init", "systemd", "kthreadd", "systemd-journald", "systemd-logind",
      "dbus-daemon", "dbus-broker", "xorg", "xwayland", "gnome-shell",
      "mutter", "kwin_x11", "kwin_wayland", "plasmashell", "sway",
      "hyprland", "weston", "pipewire", "pipewire-pulse", "wireplumber",
      "pulseaudio", "sshd", "gdm", "sddm", "lightdm", "(sd-pam)", "xvfb",
      // Linux window managers, compositors and panels
      "openbox", "i3", "xfwm4", "xfce4-panel", "xfdesktop", "marco", "mate-panel",
      "muffin", "cinnamon", "budgie-wm", "awesome", "bspwm", "fluxbox", "icewm",
      "picom", "compton", "lxpanel", "lxqt-panel", "waybar", "river", "labwc",
      "wayfire",
      // Linux desktop services on the typing and dialog path
      "ibus*", "fcitx*", "gnome-keyring-daemon", "xdg-desktop-portal*", "xdg-document-portal",
      "at-spi*", "gsd-*", "kded*", "kglobalaccel*", "ksmserver",
      // macOS
      "kernel_task", "launchd", "windowserver", "loginwindow", "coreaudiod",
      "dock", "finder", "systemuiserver",
  };
  return names;
}

PressureGate::PressureGate(double high_percent, double low_percent)
    : high_(high_percent), low_(low_percent) {}

bool PressureGate::update(double used_percent) {
  if (active_) {
    if (used_percent <= low_) active_ = false;
  } else if (used_percent >= high_) {
    active_ = true;
  }
  return active_;
}

ActivityTracker::ActivityTracker(double active_cpu_percent)
    : active_cpu_percent_(active_cpu_percent) {}

void ActivityTracker::observe(const std::vector<ProcessInfo>& procs,
                              double now_s) {
  std::unordered_map<int, Entry> next;
  next.reserve(procs.size());
  for (const auto& p : procs) {
    const auto it = entries_.find(p.pid);
    Entry e;
    if (it == entries_.end() || it->second.name != p.name ||
        it->second.start_time != p.start_time) {
      // New process, or the OS reused the pid: assume it is active.
      e.name = p.name;
      e.start_time = p.start_time;
      e.last_active_s = now_s;
    } else {
      e = it->second;
      const double dt = now_s - e.seen_s;
      if (dt > 0) {
        const double cpu_delta_ms =
            p.cpu_time_ms > e.cpu_ms
                ? static_cast<double>(p.cpu_time_ms - e.cpu_ms)
                : 0.0;
        const double cpu_percent = 100.0 * cpu_delta_ms / (dt * 1000.0);
        e.cpu_percent = cpu_percent;
        if (cpu_percent >= active_cpu_percent_) e.last_active_s = now_s;
      }
    }
    e.cpu_ms = p.cpu_time_ms;
    e.seen_s = now_s;
    next[p.pid] = e;
  }
  entries_.swap(next);
}

double ActivityTracker::idle_seconds(int pid, double now_s) const {
  const auto it = entries_.find(pid);
  if (it == entries_.end()) return 0.0;
  return std::max(0.0, now_s - it->second.last_active_s);
}

double ActivityTracker::cpu_percent(int pid) const {
  const auto it = entries_.find(pid);
  return it == entries_.end() ? 0.0 : it->second.cpu_percent;
}

const char* verdict_label(Verdict v) {
  switch (v) {
    case Verdict::Candidate: return "can trim";
    case Verdict::Self: return "autoswap";
    case Verdict::Foreground: return "foreground app";
    case Verdict::System: return "system";
    case Verdict::Protected: return "protected";
    case Verdict::TooSmall: return "small";
    case Verdict::CoolingDown: return "trimmed recently";
    case Verdict::RecentlyActive: return "in use";
  }
  return "?";
}

Verdict classify(const ProcessInfo& p, const Config& cfg,
                 const SelectionContext& ctx) {
  if (p.pid == ctx.self_pid) return Verdict::Self;
  if (ctx.foreground_pid > 0 && p.pid == ctx.foreground_pid) {
    return Verdict::Foreground;
  }
  if (p.pid <= 1 || matches_any(p, system_process_names())) {
    return Verdict::System;
  }
  if (matches_any(p, cfg.protected_names)) return Verdict::Protected;
  if (p.rss_bytes < cfg.min_rss_bytes) return Verdict::TooSmall;
  if (ctx.last_trim_s) {
    const auto it = ctx.last_trim_s->find(p.pid);
    if (it != ctx.last_trim_s->end() && ctx.now_s - it->second < cfg.cooldown_s) {
      return Verdict::CoolingDown;
    }
  }
  if (ctx.tracker && ctx.tracker->idle_seconds(p.pid, ctx.now_s) < cfg.idle_s) {
    return Verdict::RecentlyActive;
  }
  return Verdict::Candidate;
}

std::vector<ProcessInfo> select_victims(const std::vector<ProcessInfo>& procs,
                                        const Config& cfg,
                                        const SelectionContext& ctx,
                                        std::uint64_t bytes_needed) {
  if (bytes_needed == 0 || cfg.max_per_cycle <= 0) return {};

  std::vector<ProcessInfo> candidates;
  for (const auto& p : procs) {
    if (classify(p, cfg, ctx) == Verdict::Candidate) candidates.push_back(p);
  }
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const ProcessInfo& a, const ProcessInfo& b) {
                     return a.rss_bytes > b.rss_bytes;
                   });

  std::vector<ProcessInfo> picked;
  std::uint64_t covered = 0;
  for (const auto& p : candidates) {
    if (static_cast<int>(picked.size()) >= cfg.max_per_cycle) break;
    picked.push_back(p);
    covered += p.rss_bytes;
    if (covered >= bytes_needed) break;
  }
  return picked;
}

}  // namespace autoswap

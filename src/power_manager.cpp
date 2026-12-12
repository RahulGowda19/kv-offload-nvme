#include "autoswap/power_manager.h"

#include <algorithm>
#include <unordered_map>

#include "autoswap/group.h"

namespace autoswap {

namespace {

bool is_system(const ProcessInfo& p) {
  if (p.pid <= 1 || p.os_process) return true;
  for (const auto& n : system_process_names()) {
    if (name_matches(p.name, p.name_truncated, n)) return true;
  }
  return false;
}

}  // namespace

PowerManager::PowerManager(Platform& platform, const Config& cfg,
                           const StateStore* store)
    : platform_(platform),
      cfg_(cfg),
      store_(store),
      fg_ok_(platform.support(Feature::Foreground).available),
      eco_ok_(platform.support(Feature::Eco).available),
      hot_ok_(platform.support(Feature::HotLimit).available),
      boost_ok_(platform.support(Feature::Boost).available),
      freeze_ok_(platform.support(Feature::Freeze).available),
      heat_ok_(platform.support(Feature::Heat).available),
      busy_ok_(platform.support(Feature::Busy).available),
      gate_(cfg.cpu_high_percent, cfg.cpu_low_percent) {}

bool PowerManager::has(int pid, ChangeKind kind) const {
  return std::any_of(changes_.begin(), changes_.end(), [&](const Change& c) {
    return c.pid == pid && c.kind == kind;
  });
}

void PowerManager::apply(const ProcessInfo& p, ChangeKind kind,
                         std::vector<PowerEvent>& ev) {
  if (refused_kinds_.count({p.pid, p.start_time, kind})) return;  // asked once already
  Change c;
  c.pid = p.pid;
  c.start_time = p.start_time;
  c.name = p.name;
  c.kind = kind;
  c.applied_stamp = platform_.now_stamp();

  PowerEvent e;
  e.process = p;
  e.kind = kind;
  e.dry_run = cfg_.dry_run;
  if (cfg_.dry_run) {
    c.undo = "dry-run";
  } else {
    std::string error;
    if (!platform_.apply(p, kind, c, error)) {
      // Do not ask again. Only a refused eco means "leave this app alone";
      // a refused freeze or boost must not undo its eco.
      refused_kinds_.insert({p.pid, p.start_time, kind});
      if (kind == ChangeKind::Eco) refused_.insert({p.pid, p.start_time});
      e.ok = false;
      e.message = error;
      ev.push_back(e);
      return;
    }
  }
  changes_.push_back(c);
  dirty_ = true;
  ev.push_back(e);
}

void PowerManager::undo(int pid, ChangeKind kind, const std::string& why,
                        std::vector<PowerEvent>& ev) {
  const auto it = std::find_if(changes_.begin(), changes_.end(), [&](const Change& c) {
    return c.pid == pid && c.kind == kind;
  });
  if (it == changes_.end()) return;
  const Change c = *it;
  changes_.erase(it);
  dirty_ = true;

  // The pid now belongs to another process (or none): never touch it. Only
  // a change that lives on beyond its process (a Linux app scope) is still
  // undone, and the platform then does not touch the pid.
  const std::uint64_t now_start = platform_.start_time_of(c.pid);
  if ((now_start == 0 || now_start != c.start_time) && !platform_.outlives_process(c)) {
    return;
  }

  PowerEvent e;
  e.process.pid = c.pid;
  e.process.name = c.name;
  e.process.start_time = c.start_time;
  e.kind = c.kind;
  e.applied = false;
  e.dry_run = cfg_.dry_run;
  e.message = why;
  if (!cfg_.dry_run) {
    std::string error;
    if (!platform_.restore(c, error)) {
      e.ok = false;
      e.message = error;
    }
  }
  ev.push_back(e);
}

void PowerManager::undo_slowdowns(int pid, const std::string& why,
                                  std::vector<PowerEvent>& ev) {
  undo(pid, ChangeKind::Freeze, why, ev);
  undo(pid, ChangeKind::EcoHot, why, ev);
  undo(pid, ChangeKind::Eco, why, ev);
}

bool PowerManager::boostable(const ProcessInfo& p) const {
  return p.own && !is_system(p) && p.pid != platform_.self_pid() &&
         !name_matches(p.name, p.name_truncated, "autoswap");
}

void PowerManager::boost_group(std::vector<PowerEvent>& ev) {
  // Unboost first: anyone no longer part of the app in use.
  std::vector<int> stale;
  for (const auto& c : changes_) {
    if (c.kind == ChangeKind::Boost && !group_.count(c.pid)) stale.push_back(c.pid);
  }
  for (int pid : stale) undo(pid, ChangeKind::Boost, "no longer in front", ev);

  if (!cfg_.boost || !boost_ok_) return;
  for (const auto& p : procs_) {
    if (group_.count(p.pid) && boostable(p) && !has(p.pid, ChangeKind::Boost)) {
      apply(p, ChangeKind::Boost, ev);
    }
  }
}

void PowerManager::save() {
  if (!dirty_) return;
  dirty_ = false;
  if (store_ && !cfg_.dry_run) store_->save(changes_);
}

void PowerManager::adopt_children(const std::vector<ProcessInfo>& procs) {
  if (changes_.empty()) return;
  std::unordered_map<int, int> parent;
  for (const auto& p : procs) parent[p.pid] = p.ppid;
  const auto descends_from = [&](int pid, int ancestor) {
    int up = pid;
    for (int hops = 0; hops < 64; ++hops) {
      const auto it = parent.find(up);
      if (it == parent.end() || it->second <= 1) return false;
      up = it->second;
      if (up == ancestor) return true;
    }
    return false;
  };
  const std::vector<Change> current = changes_;
  for (const Change& c : current) {
    if (c.applied_stamp == 0 || c.kind == ChangeKind::Freeze || platform_.outlives_process(c)) {
      continue;  // scope changes already cover the whole scope
    }
    for (const auto& p : procs) {
      if (!p.own || p.start_time <= c.applied_stamp || has(p.pid, c.kind) ||
          !descends_from(p.pid, c.pid)) {
        continue;
      }
      Change child = c;
      child.pid = p.pid;
      child.start_time = p.start_time;
      child.name = p.name;
      changes_.push_back(child);
      dirty_ = true;
    }
  }
}

std::vector<PowerEvent> PowerManager::undo_all(const std::string& why) {
  std::vector<PowerEvent> ev;
  while (!changes_.empty()) {
    const Change c = changes_.back();
    undo(c.pid, c.kind, why, ev);
  }
  dirty_ = true;
  save();
  return ev;
}

std::vector<PowerEvent> PowerManager::restore_all(const std::string& why) {
  // Look again: children started since the last scan inherited changes too.
  if (!changes_.empty()) {
    procs_ = platform_.list_processes();
    adopt_children(procs_);
  }
  return undo_all(why);
}

PowerReport PowerManager::scan(const std::vector<ProcessInfo>& procs,
                               const ActivityTracker& activity, double now_s) {
  PowerReport r;
  procs_ = procs;

  // Forget changes to processes that exited or whose pid was reused: there
  // is nothing left to undo, and the new owner of the pid must not be touched.
  std::unordered_map<int, std::uint64_t> alive;
  alive.reserve(procs.size());
  for (const auto& p : procs) alive[p.pid] = p.start_time;
  const auto gone = [&](int pid, std::uint64_t start) {
    const auto it = alive.find(pid);
    return it == alive.end() || it->second != start;
  };
  // Children started after their parent was slowed inherited it: record
  // them before the parent's own record can go away.
  adopt_children(procs);
  for (const auto& c : std::vector<Change>(changes_)) {
    if (gone(c.pid, c.start_time)) undo(c.pid, c.kind, "app exited", r.events);
  }
  for (auto it = refused_.begin(); it != refused_.end();) {
    it = gone(it->first, it->second) ? refused_.erase(it) : std::next(it);
  }
  for (auto it = refused_kinds_.begin(); it != refused_kinds_.end();) {
    it = gone(std::get<0>(*it), std::get<1>(*it)) ? refused_kinds_.erase(it) : std::next(it);
  }

  // Review the machine's resources.
  const CpuTimes cpu = platform_.cpu_times();
  r.cpu_percent = have_cpu_ ? cpu_percent_between(last_cpu_, cpu) : 0.0;
  last_cpu_ = cpu;
  have_cpu_ = true;
  heat_level_ = heat_.update(heat_ok_ ? platform_.heat_level() : HeatLevel::Unknown, now_s);
  r.heat = heat_level_;
  r.source = platform_.power_source();
  gate_.update({r.cpu_percent, heat_level_, r.source}, now_s);
  r.gate_open = cfg_.always || gate_.open();
  r.gate_reason = cfg_.always ? "always on (--always)" : gate_.reason();
  r.gate_changed = r.gate_open != was_open_;
  was_open_ = r.gate_open;

  const int fg = fg_ok_ ? platform_.foreground_pid() : kForegroundUnknown;
  r.foreground_known = fg > 0;
  if (fg == kForegroundGhost) {
    for (const auto& c : std::vector<Change>(changes_)) {
      if (c.kind == ChangeKind::Freeze) undo(c.pid, c.kind, "a frozen app was clicked", r.events);
    }
    save();
    return r;
  }
  last_fg_ = fg;
  if (fg <= 0) {
    const auto undone = undo_all("cannot see which app is in front");
    r.events.insert(r.events.end(), undone.begin(), undone.end());
    return r;
  }
  if (!r.gate_open) {
    if (!changes_.empty()) {
      const auto undone = undo_all("machine is calm");
      r.events.insert(r.events.end(), undone.begin(), undone.end());
    }
    return r;
  }

  group_ = foreground_group(procs, fg);
  std::unordered_set<int> keep = group_;
  keep.insert(platform_.self_pid());
  const auto parents = ancestors_of(procs, keep);

  PowerContext ctx;
  ctx.self_pid = platform_.self_pid();
  ctx.group = &group_;
  ctx.refused = &refused_;
  ctx.now_s = now_s;

  // Ask the OS about sound, mic and camera only for apps we might slow.
  std::vector<int> candidates;
  for (const auto& p : procs) {
    if (power_verdict(p, cfg_, ctx) == PowerVerdict::Eligible) candidates.push_back(p.pid);
  }
  const std::vector<int> busy_now =
      busy_ok_ && !candidates.empty() ? platform_.busy_pids(candidates) : std::vector<int>{};
  busy_.observe(procs, busy_now, now_s);
  ctx.busy = &busy_;
  // A call or a song runs in one process of an app (a browser's audio
  // service), but the whole app takes part: keep all of it at full speed.
  std::unordered_set<int> busy_apps;
  for (const auto& p : procs) {
    if (busy_.busy(p.pid, now_s)) {
      const auto family = app_family(procs, p.pid);
      busy_apps.insert(family.begin(), family.end());
    }
  }
  ctx.busy_set = &busy_apps;

  // The app in use, and whatever started it: full speed. A slowed or frozen
  // parent (a launcher, a sandbox wrapper) would hold the app back.
  for (int pid : group_) undo_slowdowns(pid, "in front", r.events);
  for (int pid : parents) undo_slowdowns(pid, "started the app in front", r.events);
  boost_group(r.events);

  const bool warm = heat_level_ == HeatLevel::Warm || heat_level_ == HeatLevel::Hot;
  const bool hot = heat_level_ == HeatLevel::Hot;
  const double trigger = warm ? 0.5 : cfg_.active_cpu_percent;

  for (const auto& p : procs) {
    if (group_.count(p.pid)) continue;
    const PowerVerdict v = power_verdict(p, cfg_, ctx);
    if (v != PowerVerdict::Eligible) {
      undo_slowdowns(p.pid, power_verdict_label(v), r.events);
      continue;
    }
    // Parents of the app in use (a launcher, the terminal it was started
    // from) are never slowed: on Linux eco can act on a whole app scope,
    // which would include the app in use.
    if (cfg_.eco && eco_ok_ && !has(p.pid, ChangeKind::Eco) && !parents.count(p.pid) &&
        activity.cpu_percent(p.pid) >= trigger) {
      apply(p, ChangeKind::Eco, r.events);
    }
    if (hot && hot_ok_ && has(p.pid, ChangeKind::Eco) && !has(p.pid, ChangeKind::EcoHot)) {
      apply(p, ChangeKind::EcoHot, r.events);
    } else if (!hot && has(p.pid, ChangeKind::EcoHot)) {
      undo(p.pid, ChangeKind::EcoHot, "no longer hot", r.events);
    }
    if (cfg_.freeze && freeze_ok_ && !has(p.pid, ChangeKind::Freeze) &&
        !parents.count(p.pid) && activity.idle_seconds(p.pid, now_s) >= cfg_.freeze_after_s) {
      apply(p, ChangeKind::Freeze, r.events);
    }
  }
  save();
  return r;
}

std::vector<PowerEvent> PowerManager::foreground_tick(int fg_pid, double /*now_s*/) {
  std::vector<PowerEvent> ev;
  if (fg_pid == last_fg_) return ev;
  last_fg_ = fg_pid;

  if (fg_pid == kForegroundGhost) {
    for (const auto& c : std::vector<Change>(changes_)) {
      if (c.kind == ChangeKind::Freeze) undo(c.pid, c.kind, "a frozen app was clicked", ev);
    }
    save();
    return ev;
  }
  if (fg_pid <= 0) return restore_all("cannot see which app is in front");

  // Look again: the new app may have just started, and children may have
  // inherited a slowdown since the last scan.
  procs_ = platform_.list_processes();
  adopt_children(procs_);
  group_ = foreground_group(procs_, fg_pid);
  for (int pid : group_) undo_slowdowns(pid, "in front", ev);
  for (int pid : ancestors_of(procs_, group_)) undo_slowdowns(pid, "started the app in front", ev);
  if (was_open_) {
    boost_group(ev);
  } else {
    std::vector<int> boosted;
    for (const auto& c : changes_) {
      if (c.kind == ChangeKind::Boost) boosted.push_back(c.pid);
    }
    for (int pid : boosted) undo(pid, ChangeKind::Boost, "no longer in front", ev);
  }
  save();
  return ev;
}

}  // namespace autoswap

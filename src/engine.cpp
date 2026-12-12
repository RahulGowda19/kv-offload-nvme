#include "autoswap/engine.h"

#include <unordered_set>
#include <utility>

namespace autoswap {

Engine::Engine(Platform& platform, Config cfg)
    : platform_(platform),
      cfg_(std::move(cfg)),
      gate_(cfg_.high_percent, cfg_.low_percent),
      tracker_(cfg_.active_cpu_percent) {}

CycleReport Engine::run_cycle(double now_s) {
  CycleReport r;
  r.memory = platform_.memory_status();
  procs_ = platform_.list_processes();
  const auto& procs = procs_;

  // Learn idle times on every check, not only under pressure, so the
  // first trim can happen as soon as pressure arrives.
  tracker_.observe(procs, now_s);

  // Drop cooldowns that have expired or whose process has exited.
  std::unordered_set<int> alive;
  alive.reserve(procs.size());
  for (const auto& p : procs) alive.insert(p.pid);
  for (auto it = last_trim_s_.begin(); it != last_trim_s_.end();) {
    const bool expired = now_s - it->second >= cfg_.cooldown_s;
    it = (expired || !alive.count(it->first)) ? last_trim_s_.erase(it)
                                               : std::next(it);
  }

  const bool was_trimming = gate_.active();
  r.trimming = gate_.update(r.memory.used_percent());
  r.state_changed = r.trimming != was_trimming;
  r.trim_supported = platform_.can_trim();
  if (!r.trimming) return r;

  const auto target = static_cast<std::uint64_t>(
      static_cast<double>(r.memory.total_bytes) * cfg_.low_percent / 100.0);
  const auto used = r.memory.used_bytes();
  r.bytes_needed = used > target ? used - target : 0;
  if (!r.trim_supported) return r;

  SelectionContext ctx;
  ctx.self_pid = platform_.self_pid();
  ctx.foreground_pid = platform_.foreground_pid();
  ctx.now_s = now_s;
  ctx.tracker = &tracker_;
  ctx.last_trim_s = &last_trim_s_;

  for (const auto& victim : select_victims(procs, cfg_, ctx, r.bytes_needed)) {
    TrimAction a;
    a.process = victim;
    a.dry_run = cfg_.dry_run;
    if (!cfg_.dry_run) a.result = platform_.trim(victim.pid);
    last_trim_s_[victim.pid] = now_s;
    r.actions.push_back(std::move(a));
  }
  return r;
}

}  // namespace autoswap

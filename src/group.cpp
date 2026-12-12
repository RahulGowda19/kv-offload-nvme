#include "autoswap/group.h"

#include <deque>
#include <unordered_map>

#include "autoswap/policy.h"

namespace autoswap {

std::unordered_set<int> foreground_group(const std::vector<ProcessInfo>& procs,
                                         int fg_pid) {
  std::unordered_set<int> group;
  if (fg_pid <= 0) return group;
  group.insert(fg_pid);

  const ProcessInfo* front = nullptr;
  std::unordered_map<int, std::vector<int>> children;
  for (const auto& p : procs) {
    if (p.pid == fg_pid) front = &p;
    if (p.ppid > 0 && p.ppid != p.pid) children[p.ppid].push_back(p.pid);
  }
  if (!front) return group;

  std::deque<int> todo = {fg_pid};
  while (!todo.empty()) {
    const int pid = todo.front();
    todo.pop_front();
    const auto it = children.find(pid);
    if (it == children.end()) continue;
    for (int child : it->second) {
      if (group.insert(child).second) todo.push_back(child);
    }
  }
  for (const auto& p : procs) {
    if (!front->name.empty() &&
        name_matches(p.name, p.name_truncated, front->name)) {
      group.insert(p.pid);
    }
  }
  return group;
}

std::unordered_set<int> app_family(const std::vector<ProcessInfo>& procs, int pid) {
  std::unordered_map<int, const ProcessInfo*> by_pid;
  for (const auto& p : procs) by_pid[p.pid] = &p;
  int root = pid;
  std::unordered_set<int> seen = {pid};
  for (;;) {
    const auto it = by_pid.find(root);
    if (it == by_pid.end()) break;
    const auto up = by_pid.find(it->second->ppid);
    if (up == by_pid.end()) break;
    const ProcessInfo& parent = *up->second;
    bool os = parent.pid <= 1 || parent.os_process || !parent.own;
    for (const auto& n : system_process_names()) {
      if (os) break;
      os = name_matches(parent.name, parent.name_truncated, n);
    }
    if (os || !seen.insert(parent.pid).second) break;
    root = parent.pid;
  }
  return foreground_group(procs, root);
}

std::unordered_set<int> ancestors_of(const std::vector<ProcessInfo>& procs,
                                     const std::unordered_set<int>& pids) {
  std::unordered_map<int, int> parent;
  for (const auto& p : procs) parent[p.pid] = p.ppid;

  std::unordered_set<int> out;
  for (int start : pids) {
    std::unordered_set<int> seen = {start};
    auto it = parent.find(start);
    while (it != parent.end()) {
      const int up = it->second;
      if (up <= 1 || !seen.insert(up).second) break;
      if (!pids.count(up)) out.insert(up);
      it = parent.find(up);
    }
  }
  return out;
}

}  // namespace autoswap

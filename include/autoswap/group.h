#pragma once

// Which processes belong to the app in use. Browsers and Electron apps run
// many helper processes, so the "foreground group" is the front process,
// everything it started, and every process with the same name.

#include <unordered_set>
#include <vector>

#include "autoswap/types.h"

namespace autoswap {

// Empty when fg_pid is not a process id (unknown or ghost). A pid missing
// from procs (just started) is a group of one.
std::unordered_set<int> foreground_group(const std::vector<ProcessInfo>& procs,
                                         int fg_pid);

// Every parent, grandparent... of the given pids, not counting the pids
// themselves or pid 0 and 1. Safe against parent loops.
std::unordered_set<int> ancestors_of(const std::vector<ProcessInfo>& procs,
                                     const std::unordered_set<int>& pids);

// Every process of the app `pid` belongs to: walk up to the app's first
// process (whose parent is the OS: launchd, systemd, explorer...) and take
// its group. Used to keep a whole browser at full speed when its audio
// process plays a call.
std::unordered_set<int> app_family(const std::vector<ProcessInfo>& procs, int pid);

}  // namespace autoswap

#pragma once

// Pure parsers for the Linux backend: /proc and /sys text, pactl JSON, and
// the Hyprland and sway IPC replies. They compile on every OS so the unit
// tests run everywhere.

#include <cstdint>
#include <string>
#include <vector>

#include "autoswap/types.h"

namespace autoswap {

// First "cpu" line of /proc/stat: busy = total - idle - iowait.
CpuTimes parse_proc_stat_cpu(const std::string& proc_stat);

// The app's own systemd scope from /proc/<pid>/cgroup (cgroup v2 "0::"
// line whose last part is "app-*.scope"); empty otherwise.
std::string app_scope_of(const std::string& proc_pid_cgroup);

// read_bytes + write_bytes from /proc/<pid>/io: real disk I/O (a download is
// written to disk). rchar/wchar are not used: they count /dev/null and pipes.
std::uint64_t parse_proc_io_bytes(const std::string& proc_pid_io);

// `pactl -f json list sink-inputs` / `source-outputs`: the
// application.process.id of every stream that is not corked (paused).
std::vector<int> parse_pactl_active_pids(const std::string& json);

// First "key": <integer> anywhere in the JSON; -1 when missing.
int parse_json_int_field(const std::string& json, const std::string& key);

// sway get_tree reply: pid of the node with "focused": true; -1 when none.
int sway_focused_pid(const std::string& tree_json);

// "16-19,22" -> 16 17 18 19 22 (sysfs CPU lists).
std::vector<int> parse_cpu_list(const std::string& text);

// A cgroup path restore may write to: one of the user's own app scopes
// (/user.slice/user-UID.slice/user@UID.service/.../app-*.scope).
bool user_app_scope(const std::string& scope, long uid);

// An I/O priority restore may set: none, best effort or idle; never real time.
bool safe_ioprio(int value);

}  // namespace autoswap

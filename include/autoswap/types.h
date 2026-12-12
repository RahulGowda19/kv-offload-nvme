#pragma once

#include <cstdint>
#include <string>

namespace autoswap {

inline constexpr const char* kVersion = "0.1.0";

inline constexpr std::uint64_t kMiB = 1024ull * 1024ull;
inline constexpr std::uint64_t kGiB = 1024ull * kMiB;

// A snapshot of physical memory and swap (pagefile on Windows).
struct MemoryStatus {
  std::uint64_t total_bytes = 0;
  std::uint64_t available_bytes = 0;
  std::uint64_t swap_total_bytes = 0;
  std::uint64_t swap_used_bytes = 0;

  std::uint64_t used_bytes() const {
    return total_bytes > available_bytes ? total_bytes - available_bytes : 0;
  }
  double used_percent() const {
    if (total_bytes == 0) return 0.0;
    return 100.0 * static_cast<double>(used_bytes()) /
           static_cast<double>(total_bytes);
  }
};

struct ProcessInfo {
  int pid = 0;
  std::string name;
  // Linux cuts process names at 15 characters; the policy then matches by
  // prefix so "ollama_llama_server" still matches "ollama_llama_se".
  bool name_truncated = false;
  std::uint64_t rss_bytes = 0;    // memory currently in RAM
  std::uint64_t cpu_time_ms = 0;  // total CPU time used since start
  int ppid = 0;                   // parent process id; 0 when unknown
  // When the process started, in an OS-specific unit; 0 when unknown. The
  // same pid with a different start_time is a different process.
  std::uint64_t start_time = 0;
  bool own = true;                // owned by the user running autoswap
  // Part of the OS though run as the user (macOS /System, Windows
  // C:\\Windows): never slowed or frozen, since apps wait on them.
  bool os_process = false;
  std::uint64_t io_bytes = 0;     // bytes read + written since start
};

// Total CPU time of the whole machine, in an OS-specific unit.
struct CpuTimes {
  std::uint64_t busy = 0;
  std::uint64_t total = 0;
};

enum class HeatLevel { Unknown, Normal, Warm, Hot };

enum class PowerSource { Unknown, Charger, Battery };

// One reading for `autoswap power`; -1 means not available on this machine.
struct PowerReading {
  double system_watts = -1;  // whole machine
  double cpu_watts = -1;     // CPU package
  double temp_c = -1;        // hottest CPU sensor
  HeatLevel heat = HeatLevel::Unknown;
  PowerSource source = PowerSource::Unknown;
};

// Whether a feature works on this machine, and why not when it does not.
struct FeatureSupport {
  bool available = false;
  std::string note;
};

enum class ChangeKind { Eco, EcoHot, Boost, Freeze };

// One change autoswap made to a process, with what is needed to undo it.
struct Change {
  int pid = 0;
  std::uint64_t start_time = 0;
  std::string name;
  ChangeKind kind = ChangeKind::Eco;
  std::string undo;  // platform-private; no tabs or newlines
  // When it was applied, in start_time units (0 = unknown). Child processes
  // started after this inherited the change from the OS.
  std::uint64_t applied_stamp = 0;
};

struct TrimResult {
  bool ok = false;
  std::uint64_t bytes_before = 0;  // RSS before the trim
  std::uint64_t bytes_after = 0;   // RSS right after the trim
  std::string message;             // reason when ok == false

  std::uint64_t freed_bytes() const {
    return bytes_before > bytes_after ? bytes_before - bytes_after : 0;
  }
};

}  // namespace autoswap

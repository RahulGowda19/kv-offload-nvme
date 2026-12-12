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

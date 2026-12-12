#pragma once

// The only OS-specific part of autoswap. One implementation per OS lives in
// src/platform/{linux,windows,macos}.cpp; each file compiles to nothing on
// the other systems, so every build can list all three.

#include <memory>
#include <string>
#include <vector>

#include "autoswap/sysinfo.h"
#include "autoswap/types.h"

namespace autoswap {

class Platform {
 public:
  virtual ~Platform() = default;

  virtual std::string name() const = 0;
  // False where the OS does not let one program page out another (macOS).
  virtual bool can_trim() const = 0;
  // What trimming needs on this OS, or why it is unavailable.
  virtual std::string trim_note() const = 0;

  virtual MemoryStatus memory_status() = 0;
  virtual std::vector<ProcessInfo> list_processes() = 0;
  // The app the user is looking at; -1 when the OS cannot tell.
  virtual int foreground_pid() = 0;
  virtual int self_pid() = 0;
  // Moves the process's memory out of RAM into swap / the pagefile.
  virtual TrimResult trim(int pid) = 0;
  // Runs autoswap itself at low CPU and disk priority.
  virtual void lower_own_priority() = 0;
  // OS, hardware, swap and permissions, for `autoswap check`.
  virtual SystemReport system_report() = 0;
};

std::unique_ptr<Platform> make_platform();

}  // namespace autoswap

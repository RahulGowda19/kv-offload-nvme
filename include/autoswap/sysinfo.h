#pragma once

// `autoswap check`: what this machine is, and whether autoswap can work on
// it. The platform backends fill a SystemReport; assess() turns it into a
// verdict with fixes. assess() and the parse helpers are pure, so they are
// unit tested on every OS.

#include <cstdint>
#include <string>
#include <vector>

#include "autoswap/types.h"

namespace autoswap {

enum class DiskKind { Unknown, Nvme, Ssd, Hdd, Zram };

const char* disk_kind_label(DiskKind k);

struct SwapArea {
  std::string where;   // "/swapfile", "/dev/nvme0n1p3", "C:\pagefile.sys"
  std::string device;  // "nvme0n1", "sda", "C:"; empty when unknown
  DiskKind kind = DiskKind::Unknown;
  std::uint64_t size_bytes = 0;  // 0 when unknown
};

struct SystemReport {
  std::string os;          // "Linux", "Windows", "macOS"
  std::string os_version;  // "Ubuntu 24.04.1 LTS", "Windows 11 (build 22631)"
  std::string kernel;      // "6.8.0-117-generic"
  std::string arch;        // "x86_64", "arm64"
  std::string model;       // hardware model, when known
  std::string cpu_name;    // CPU model, when known
  int cpu_count = 0;
  MemoryStatus memory;
  std::vector<SwapArea> swap_areas;
  bool swap_managed_by_os = false;  // macOS sizes and places swap itself
  bool can_trim = false;
  std::string trim_note;
  bool has_permission = false;  // root / CAP_SYS_NICE / Administrator

  // Power and heat features on this machine.
  FeatureSupport foreground;   // can autoswap see the app in use?
  FeatureSupport eco;
  FeatureSupport boost;
  FeatureSupport freeze;
  FeatureSupport heat;         // heat sensor or thermal pressure
  FeatureSupport power_meter;  // watts for `autoswap power`
};

enum class CheckLevel { Ok, Info, Warn, Fail };

struct CheckItem {
  CheckLevel level = CheckLevel::Info;
  std::string title;
  std::string detail;
  std::string fix;  // what to do; empty when nothing is needed
};

enum class Readiness {
  Ready,        // everything autoswap can do here is set up
  NeedsSetup,   // some features need the Fail items fixed; the rest work
  MonitorOnly,  // it can neither trim nor slow apps here; it only reports
};

struct Assessment {
  Readiness readiness = Readiness::MonitorOnly;
  std::vector<CheckItem> items;
};

Assessment assess(const SystemReport& report);

// ---- helpers for the platform backends ------------------------------------

struct ProcSwapsEntry {
  std::string path;
  std::string type;  // "file" or "partition"
  std::uint64_t size_bytes = 0;
};

// Parses Linux /proc/swaps.
std::vector<ProcSwapsEntry> parse_proc_swaps(const std::string& text);

// Kind of a Linux block device from its name ("nvme0n1", "zram0", "sda")
// and /sys/block/<name>/queue/rotational (1, 0, or -1 when unknown).
DiskKind disk_kind_for_block(const std::string& block_name, int rotational);

// True when a kernel release like "5.15.0-91-generic" is at least major.minor.
bool kernel_version_at_least(const std::string& release, int major, int minor);

// PRETTY_NAME from /etc/os-release, without quotes; empty when missing.
std::string os_release_pretty_name(const std::string& os_release_text);

// First "model name" from /proc/cpuinfo; empty when missing.
std::string cpuinfo_model_name(const std::string& cpuinfo_text);

// Drive letter of a Windows pagefile entry ("\??\C:\pagefile.sys" -> 'C');
// 0 when there is none.
char pagefile_drive_letter(const std::string& entry);

}  // namespace autoswap

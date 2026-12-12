#include "autoswap/sysinfo.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace autoswap {

namespace {

std::string gb(std::uint64_t bytes) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1f GB",
                static_cast<double>(bytes) / static_cast<double>(kGiB));
  return buf;
}

std::string trim_spaces(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

const char* const kLinuxSwapFix =
    "create a swap file on your NVMe: sudo fallocate -l 16G /swapfile && "
    "sudo chmod 600 /swapfile && sudo mkswap /swapfile && sudo swapon "
    "/swapfile (README shows how to keep it after reboot)";

const char* const kWindowsSwapFix =
    "Win+R -> sysdm.cpl -> Advanced -> Performance Settings -> Advanced -> "
    "Virtual memory -> Change -> select your NVMe drive -> System managed size";

CheckItem trimming_item(const SystemReport& r) {
  if (r.can_trim) {
    const std::string how = r.os == "Windows" ? "EmptyWorkingSet"
                            : r.os == "Linux" ? "process_madvise"
                                              : "the OS";
    return {CheckLevel::Ok, "Trimming",
            r.os + " can push idle apps to swap (" + how + ")", ""};
  }
  if (r.os == "Linux") {
    return {CheckLevel::Warn, "Trimming",
            "kernel " + r.kernel + " is older than 5.10, so autoswap only monitors",
            "upgrade to kernel 5.10 or newer (Ubuntu 22.04+, Debian 11+, "
            "Fedora, Arch, RHEL 9+)"};
  }
  return {CheckLevel::Info, "Trimming",
          r.trim_note.empty() ? r.os + " does not allow trimming other apps; monitor only"
                              : r.trim_note,
          ""};
}

CheckItem swap_item(const SystemReport& r) {
  if (r.swap_managed_by_os) {
    return {CheckLevel::Ok, "Swap", r.os + " creates and sizes swap by itself", ""};
  }
  const std::string fix = r.os == "Windows" ? kWindowsSwapFix : kLinuxSwapFix;
  const std::uint64_t total = r.memory.swap_total_bytes;
  if (total == 0) {
    return {CheckLevel::Fail, "Swap",
            "no swap found: trimmed memory would have nowhere to go", fix};
  }
  if (total < 4 * kGiB) {
    return {CheckLevel::Warn, "Swap",
            "only " + gb(total) + " of swap; 8-16 GB on the NVMe is recommended", fix};
  }
  return {CheckLevel::Ok, "Swap", gb(total) + " of swap", ""};
}

bool swap_disk_item(const SystemReport& r, CheckItem& out) {
  if (r.swap_managed_by_os || r.memory.swap_total_bytes == 0) return false;
  out.title = "Swap disk";

  const SwapArea* nvme = nullptr;
  const SwapArea* ssd = nullptr;
  const SwapArea* hdd = nullptr;
  bool all_zram = !r.swap_areas.empty();
  for (const auto& a : r.swap_areas) {
    if (a.kind == DiskKind::Nvme && !nvme) nvme = &a;
    if (a.kind == DiskKind::Ssd && !ssd) ssd = &a;
    if (a.kind == DiskKind::Hdd && !hdd) hdd = &a;
    if (a.kind != DiskKind::Zram) all_zram = false;
  }
  auto on = [](const SwapArea& a) {
    return a.where + (a.device.empty() ? "" : " on " + a.device);
  };

  if (nvme) {
    out.level = CheckLevel::Ok;
    out.detail = "swap is on NVMe (" + on(*nvme) + ")";
  } else if (ssd) {
    out.level = CheckLevel::Ok;
    out.detail = "swap is on an SSD (" + on(*ssd) + "); works, NVMe is faster";
  } else if (hdd) {
    out.level = CheckLevel::Warn;
    out.detail = "swap is on a hard disk (" + on(*hdd) +
                 "): trimmed apps will be slow to come back";
    out.fix = "move swap to your NVMe or SSD";
  } else if (all_zram) {
    out.level = CheckLevel::Warn;
    out.detail =
        "only zram swap: trimmed apps are compressed in RAM, not moved to the "
        "NVMe, so less RAM is freed";
    out.fix = std::string("add swap on your NVMe as well (keep zram): ") + kLinuxSwapFix;
  } else {
    out.level = CheckLevel::Info;
    out.detail = "could not tell which kind of disk holds swap" +
                 (r.swap_areas.empty() ? std::string()
                                       : " (" + on(r.swap_areas.front()) + ")");
  }
  return true;
}

bool permission_item(const SystemReport& r, CheckItem& out) {
  if (!r.can_trim) return false;
  out.title = "Permission";
  if (r.has_permission) {
    out.level = CheckLevel::Ok;
    out.detail = r.os == "Windows" ? "running as Administrator" : "allowed to trim other apps";
    return true;
  }
  out.level = CheckLevel::Warn;
  if (r.os == "Windows") {
    out.detail = "not Administrator: apps started as Administrator are left alone";
    out.fix = "right-click the terminal -> Run as administrator";
  } else {
    out.detail = "not root: trimming other apps needs sudo or CAP_SYS_NICE";
    out.fix =
        "run.sh starts autoswap with sudo for you; or once: sudo setcap "
        "cap_sys_nice,cap_sys_ptrace+ep build/autoswap";
  }
  return true;
}

}  // namespace

const char* disk_kind_label(DiskKind k) {
  switch (k) {
    case DiskKind::Nvme: return "NVMe";
    case DiskKind::Ssd: return "SSD";
    case DiskKind::Hdd: return "hard disk";
    case DiskKind::Zram: return "zram (compressed RAM)";
    case DiskKind::Unknown: return "unknown disk";
  }
  return "unknown disk";
}

namespace {

std::string or_default(const std::string& note, const char* fallback) {
  return note.empty() ? std::string(fallback) : note;
}

void power_items(const SystemReport& r, std::vector<CheckItem>& items) {
  if (r.foreground.available) {
    items.push_back({CheckLevel::Ok, "Foreground app",
                     or_default(r.foreground.note, "can see which app is in use"), ""});
  } else {
    items.push_back({CheckLevel::Warn, "Foreground app",
                     or_default(r.foreground.note, "cannot see which app is in use") +
                         "; eco, boost and freeze are off",
                     ""});
  }
  items.push_back({r.eco.available ? CheckLevel::Ok : CheckLevel::Warn, "Eco",
                   or_default(r.eco.note, r.eco.available
                                              ? "slows background apps when busy, hot or on battery"
                                              : "cannot slow background apps here"),
                   ""});
  items.push_back({r.boost.available ? CheckLevel::Ok : CheckLevel::Info, "Boost",
                   or_default(r.boost.note, r.boost.available ? "raises the app in use"
                                                              : "not available here"),
                   ""});
  items.push_back({r.heat.available ? CheckLevel::Ok : CheckLevel::Info, "Heat sensor",
                   or_default(r.heat.note, r.heat.available ? "reads how hot the machine is"
                                                            : "no heat reading here"),
                   ""});
  items.push_back({r.power_meter.available ? CheckLevel::Ok : CheckLevel::Info,
                   "Power meter",
                   or_default(r.power_meter.note, r.power_meter.available
                                                      ? "autoswap power can measure watts"
                                                      : "no watt reading here"),
                   ""});
  items.push_back({CheckLevel::Info, "Freeze",
                   r.freeze.available
                       ? "off unless you add --freeze (pauses apps idle in the background)"
                       : or_default(r.freeze.note, "not available here"),
                   ""});
}

}  // namespace

Assessment assess(const SystemReport& r) {
  Assessment a;
  a.items.push_back(trimming_item(r));
  a.items.push_back(swap_item(r));
  CheckItem extra;
  if (swap_disk_item(r, extra)) a.items.push_back(extra);
  extra = CheckItem{};
  if (permission_item(r, extra)) a.items.push_back(extra);
  power_items(r, a.items);

  const bool can_slow = r.foreground.available && r.eco.available;
  if (!r.can_trim && !can_slow) {
    a.readiness = Readiness::MonitorOnly;
  } else {
    a.readiness = Readiness::Ready;
    for (const auto& i : a.items) {
      if (i.level == CheckLevel::Fail) a.readiness = Readiness::NeedsSetup;
    }
  }
  return a;
}

std::vector<ProcSwapsEntry> parse_proc_swaps(const std::string& text) {
  std::vector<ProcSwapsEntry> out;
  std::istringstream is(text);
  std::string line;
  std::getline(is, line);  // header
  while (std::getline(is, line)) {
    std::istringstream ls(line);
    ProcSwapsEntry e;
    std::uint64_t size_kb = 0;
    if (ls >> e.path >> e.type >> size_kb) {
      e.size_bytes = size_kb * 1024ull;
      out.push_back(e);
    }
  }
  return out;
}

DiskKind disk_kind_for_block(const std::string& name, int rotational) {
  if (name.rfind("nvme", 0) == 0) return DiskKind::Nvme;
  if (name.rfind("zram", 0) == 0) return DiskKind::Zram;
  if (name.empty() || rotational < 0) return DiskKind::Unknown;
  return rotational == 0 ? DiskKind::Ssd : DiskKind::Hdd;
}

bool kernel_version_at_least(const std::string& release, int major, int minor) {
  int have_major = 0;
  int have_minor = 0;
  if (std::sscanf(release.c_str(), "%d.%d", &have_major, &have_minor) != 2) {
    return false;
  }
  return have_major > major || (have_major == major && have_minor >= minor);
}

std::string os_release_pretty_name(const std::string& text) {
  std::istringstream is(text);
  std::string line;
  const std::string key = "PRETTY_NAME=";
  while (std::getline(is, line)) {
    if (line.compare(0, key.size(), key) != 0) continue;
    std::string v = trim_spaces(line.substr(key.size()));
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) {
      v = v.substr(1, v.size() - 2);
    }
    return v;
  }
  return "";
}

std::string cpuinfo_model_name(const std::string& text) {
  std::istringstream is(text);
  std::string line;
  while (std::getline(is, line)) {
    if (line.compare(0, 10, "model name") != 0) continue;
    const auto colon = line.find(':');
    if (colon != std::string::npos) return trim_spaces(line.substr(colon + 1));
  }
  return "";
}

char pagefile_drive_letter(const std::string& entry) {
  std::string s = entry;
  if (s.compare(0, 4, "\\??\\") == 0) s = s.substr(4);
  if (s.size() >= 2 && s[1] == ':' && std::isalpha(static_cast<unsigned char>(s[0]))) {
    return static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
  }
  return '\0';
}

}  // namespace autoswap

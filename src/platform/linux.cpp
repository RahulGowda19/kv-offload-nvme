// Linux backend. Trimming uses process_madvise(MADV_PAGEOUT) (kernel 5.10+):
// the kernel writes the target's anonymous memory to swap right away, the
// same thing it would do later under pressure, but aimed at idle apps only.

#if defined(__linux__)

#include <dirent.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "autoswap/platform.h"
#include "autoswap/sysinfo.h"

// Older libc headers may not know these yet; the numbers are the same on
// x86_64, arm64, arm and riscv.
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_process_madvise
#define SYS_process_madvise 440
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

namespace autoswap {

namespace {

bool read_file(const std::string& path, std::string& out) {
  std::ifstream f(path);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

// Reads one "Key:   1234 kB" line from /proc/meminfo, in bytes.
std::uint64_t meminfo_bytes(const std::string& text, const std::string& key) {
  const std::string prefix = key + ":";
  std::istringstream is(text);
  std::string line;
  while (std::getline(is, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) {
      return std::strtoull(line.c_str() + prefix.size(), nullptr, 10) * 1024ull;
    }
  }
  return 0;
}

std::string kernel_release() {
  utsname u{};
  return uname(&u) == 0 ? std::string(u.release) : std::string();
}

std::string trimmed(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string real_path(const std::string& p) {
  char buf[PATH_MAX];
  return realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}

std::string base_name(const std::string& p) {
  const auto slash = p.find_last_of('/');
  return slash == std::string::npos ? p : p.substr(slash + 1);
}

// The whole disk behind a block device: a partition -> its disk; LVM, LUKS
// or RAID (device-mapper / md) -> the first device underneath.
std::string whole_disk(const std::string& name, int depth = 0) {
  if (name.empty() || depth > 4) return name;
  const std::string sys = "/sys/class/block/" + name;
  if (DIR* d = opendir((sys + "/slaves").c_str())) {
    std::string under;
    while (dirent* e = readdir(d)) {
      if (e->d_name[0] != '.') {
        under = e->d_name;
        break;
      }
    }
    closedir(d);
    if (!under.empty()) return whole_disk(under, depth + 1);
  }
  if (access((sys + "/partition").c_str(), F_OK) == 0) {
    const std::string full = real_path(sys);  // .../block/nvme0n1/nvme0n1p2
    const auto slash = full.find_last_of('/');
    if (slash != std::string::npos) return base_name(full.substr(0, slash));
  }
  return name;
}

int rotational_of(const std::string& disk) {
  std::string v;
  if (disk.empty() || !read_file("/sys/block/" + disk + "/queue/rotational", v)) {
    return -1;
  }
  v = trimmed(v);
  return v == "1" ? 1 : v == "0" ? 0 : -1;
}

// Block device that holds a swap area from /proc/swaps.
std::string block_device_of(const ProcSwapsEntry& e) {
  if (e.type == "partition") {
    const std::string dev = real_path(e.path);  // /dev/mapper/x -> /dev/dm-1
    return base_name(dev.empty() ? e.path : dev);
  }
  struct stat st {};
  if (stat(e.path.c_str(), &st) != 0) return "";
  const std::string link = "/sys/dev/block/" + std::to_string(major(st.st_dev)) +
                           ":" + std::to_string(minor(st.st_dev));
  const std::string full = real_path(link);  // empty on btrfs (virtual device)
  return full.empty() ? "" : base_name(full);
}

bool has_cap_sys_nice() {
  std::string s;
  if (!read_file("/proc/self/status", s)) return false;
  const auto pos = s.find("CapEff:");
  if (pos == std::string::npos) return false;
  const unsigned long long caps = std::strtoull(s.c_str() + pos + 7, nullptr, 16);
  return ((caps >> 23) & 1ull) != 0;  // CAP_SYS_NICE
}

class LinuxPlatform : public Platform {
 public:
  LinuxPlatform()
      : page_size_(static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE))),
        clk_tck_(static_cast<std::uint64_t>(sysconf(_SC_CLK_TCK))),
        kernel_ok_(kernel_version_at_least(kernel_release(), 5, 10)) {
    if (clk_tck_ == 0) clk_tck_ = 100;
  }

  std::string name() const override { return "Linux"; }
  bool can_trim() const override { return kernel_ok_; }

  std::string trim_note() const override {
    if (!kernel_ok_) {
      return "Trimming needs Linux kernel 5.10 or newer (process_madvise). "
             "This kernel is older, so autoswap only monitors.";
    }
    return "Uses process_madvise(MADV_PAGEOUT). Needs swap (a swap file on "
           "your NVMe) and root or CAP_SYS_NICE: run with sudo, or once run "
           "sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./autoswap";
  }

  MemoryStatus memory_status() override {
    MemoryStatus m;
    std::string text;
    if (!read_file("/proc/meminfo", text)) return m;
    m.total_bytes = meminfo_bytes(text, "MemTotal");
    m.available_bytes = meminfo_bytes(text, "MemAvailable");
    m.swap_total_bytes = meminfo_bytes(text, "SwapTotal");
    const auto swap_free = meminfo_bytes(text, "SwapFree");
    m.swap_used_bytes =
        m.swap_total_bytes > swap_free ? m.swap_total_bytes - swap_free : 0;
    return m;
  }

  std::vector<ProcessInfo> list_processes() override {
    std::vector<ProcessInfo> out;
    DIR* dir = opendir("/proc");
    if (!dir) return out;
    while (dirent* e = readdir(dir)) {
      if (!std::isdigit(static_cast<unsigned char>(e->d_name[0]))) continue;
      ProcessInfo p;
      if (read_stat(std::atoi(e->d_name), p)) out.push_back(std::move(p));
    }
    closedir(dir);
    return out;
  }

  // Linux has no desktop-wide "active window" API that works on both X11
  // and Wayland, so the foreground app is protected by being busy (it uses
  // CPU) or by --protect.
  int foreground_pid() override { return -1; }
  int self_pid() override { return static_cast<int>(getpid()); }

  TrimResult trim(int pid) override {
    TrimResult r;
    r.bytes_before = rss_of(pid);

    const long pidfd = syscall(SYS_pidfd_open, pid, 0);
    if (pidfd < 0) {
      r.message = errno == ESRCH ? "process has exited" : std::strerror(errno);
      return r;
    }

    std::vector<iovec> ranges = anonymous_ranges(pid);
    bool advised = false;
    bool fatal = false;
    int last_errno = 0;
    const std::size_t kBatch = 512;  // kernel limit is 1024 (UIO_MAXIOV)

    for (std::size_t i = 0; i < ranges.size() && !fatal;) {
      const std::size_t n = std::min(kBatch, ranges.size() - i);
      const long got = syscall(SYS_process_madvise, pidfd, &ranges[i], n,
                               MADV_PAGEOUT, 0u);
      if (got >= 0) {
        // Newer kernels stop at a range they cannot page out (locked or
        // device memory) and return the bytes done so far; skip that range.
        std::size_t done = 0;
        auto left = static_cast<std::uint64_t>(got);
        while (done < n && left >= ranges[i + done].iov_len) {
          left -= ranges[i + done].iov_len;
          ++done;
        }
        if (done > 0) advised = true;
        i += (done < n) ? done + 1 : n;
        continue;
      }
      last_errno = errno;
      if (last_errno == EPERM || last_errno == ESRCH || last_errno == ENOSYS ||
          last_errno == EBADF) {
        fatal = true;
        break;
      }
      // Kernel 5.10-5.x returns an error without saying how far it got:
      // retry this batch one range at a time.
      for (std::size_t k = 0; k < n; ++k) {
        if (syscall(SYS_process_madvise, pidfd, &ranges[i + k], 1,
                    MADV_PAGEOUT, 0u) >= 0) {
          advised = true;
        } else {
          last_errno = errno;
        }
      }
      i += n;
    }
    close(static_cast<int>(pidfd));

    r.bytes_after = rss_of(pid);
    r.ok = advised && !fatal;
    if (!r.ok) {
      if (ranges.empty()) {
        r.message = "no anonymous memory to page out";
      } else if (last_errno == EPERM) {
        r.message =
            "permission denied: run with sudo or give autoswap CAP_SYS_NICE "
            "(see README)";
      } else if (last_errno == ESRCH) {
        r.message = "process has exited";
      } else {
        r.message = std::strerror(last_errno);
      }
    }
    return r;
  }

  void lower_own_priority() override {
    setpriority(PRIO_PROCESS, 0, 10);
#ifdef SYS_ioprio_set
    // Best-effort class, lowest level: our swap writes yield to the game's
    // and editor's disk reads.
    const int kWhoProcess = 1, kClassBestEffort = 2, kLowest = 7;
    syscall(SYS_ioprio_set, kWhoProcess, 0, (kClassBestEffort << 13) | kLowest);
#endif
  }

  SystemReport system_report() override {
    SystemReport r;
    r.os = "Linux";
    std::string text;
    if (read_file("/etc/os-release", text)) r.os_version = os_release_pretty_name(text);
    if (r.os_version.empty()) r.os_version = "Linux";
    utsname u{};
    if (uname(&u) == 0) {
      r.kernel = u.release;
      r.arch = u.machine;
    }
    if (read_file("/sys/class/dmi/id/product_name", text)) {
      r.model = trimmed(text);
    } else if (read_file("/proc/device-tree/model", text)) {
      r.model = trimmed(text.c_str());  // Raspberry Pi and other boards
    }
    if (read_file("/proc/cpuinfo", text)) r.cpu_name = cpuinfo_model_name(text);
    r.cpu_count = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    r.memory = memory_status();
    if (read_file("/proc/swaps", text)) {
      for (const auto& e : parse_proc_swaps(text)) {
        SwapArea a;
        a.where = e.path;
        a.size_bytes = e.size_bytes;
        a.device = whole_disk(block_device_of(e));
        a.kind = disk_kind_for_block(a.device, rotational_of(a.device));
        r.swap_areas.push_back(a);
      }
    }
    r.can_trim = can_trim();
    r.trim_note = trim_note();
    r.has_permission = geteuid() == 0 || has_cap_sys_nice();
    return r;
  }

 private:
  bool read_stat(int pid, ProcessInfo& p) const {
    std::string stat;
    if (!read_file("/proc/" + std::to_string(pid) + "/stat", stat)) return false;
    // The name sits in parentheses and may itself contain spaces or ')'.
    const auto open = stat.find('(');
    const auto close = stat.rfind(')');
    if (open == std::string::npos || close == std::string::npos ||
        close + 2 > stat.size()) {
      return false;
    }
    p.pid = pid;
    p.name = stat.substr(open + 1, close - open - 1);
    p.name_truncated = p.name.size() >= 15;  // TASK_COMM_LEN - 1

    // Fields after the name, numbered as in `man 5 proc`: 3 = state,
    // 14 = utime, 15 = stime, 24 = rss (pages).
    std::istringstream is(stat.substr(close + 2));
    std::string state;
    is >> state;
    long long field[25] = {};
    for (int k = 4; k <= 24 && is; ++k) is >> field[k];
    if (!is) return false;

    const auto ticks = static_cast<std::uint64_t>(field[14] + field[15]);
    p.cpu_time_ms = ticks * 1000ull / clk_tck_;
    p.rss_bytes = field[24] > 0 ? static_cast<std::uint64_t>(field[24]) * page_size_ : 0;
    return true;
  }

  std::uint64_t rss_of(int pid) const {
    std::string statm;
    if (!read_file("/proc/" + std::to_string(pid) + "/statm", statm)) return 0;
    std::istringstream is(statm);
    std::uint64_t size = 0, resident = 0;
    is >> size >> resident;
    return resident * page_size_;
  }

  // Private anonymous memory (heap, stacks, malloc arenas): what swap holds.
  // File-backed pages are left to the kernel; it can drop clean ones cheaply.
  static std::vector<iovec> anonymous_ranges(int pid) {
    std::vector<iovec> out;
    std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
    std::string line;
    while (std::getline(maps, line)) {
      std::istringstream ls(line);
      std::string range, perms, offset, dev;
      unsigned long long inode = 0;
      ls >> range >> perms >> offset >> dev >> inode;
      std::string path;
      std::getline(ls >> std::ws, path);

      if (perms.size() < 4 || perms[3] != 'p') continue;  // private only
      if (perms.compare(0, 3, "---") == 0) continue;      // guard pages
      const bool anonymous =
          inode == 0 &&
          (path.empty() || path == "[heap]" || path.rfind("[stack", 0) == 0 ||
           path.rfind("[anon:", 0) == 0);
      if (!anonymous) continue;

      const auto dash = range.find('-');
      if (dash == std::string::npos) continue;
      const auto start = std::strtoull(range.c_str(), nullptr, 16);
      const auto end = std::strtoull(range.c_str() + dash + 1, nullptr, 16);
      if (end <= start) continue;
      iovec v{};
      v.iov_base = reinterpret_cast<void*>(static_cast<std::uintptr_t>(start));
      v.iov_len = static_cast<std::size_t>(end - start);
      out.push_back(v);
    }
    return out;
  }

  std::uint64_t page_size_;
  std::uint64_t clk_tck_;
  bool kernel_ok_;
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<LinuxPlatform>();
}

}  // namespace autoswap

#endif  // __linux__

// macOS backend: monitor only. macOS gives no public way for one program to
// page out another program's memory, so trim() reports that and does nothing.

#if defined(__APPLE__)

#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_page_size.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <cstring>

#include "autoswap/platform.h"

namespace autoswap {

namespace {

const char* const kMacTrimNote =
    "macOS does not allow one app to push another app's memory to swap, so "
    "autoswap only monitors here. macOS compresses and swaps memory itself; "
    "use the list to see which idle apps to close.";

std::string sysctl_string(const char* name) {
  std::size_t len = 0;
  if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) return "";
  std::string s(len, '\0');
  if (sysctlbyname(name, &s[0], &len, nullptr, 0) != 0) return "";
  s.resize(std::strlen(s.c_str()));
  return s;
}

class MacPlatform : public Platform {
 public:
  MacPlatform() : host_(mach_host_self()) {
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    ticks_to_ns_ = tb.denom == 0 ? 1.0
                                 : static_cast<double>(tb.numer) /
                                       static_cast<double>(tb.denom);
  }
  ~MacPlatform() override { mach_port_deallocate(mach_task_self(), host_); }

  std::string name() const override { return "macOS"; }
  bool can_trim() const override { return false; }
  std::string trim_note() const override { return kMacTrimNote; }

  MemoryStatus memory_status() override {
    MemoryStatus m;
    std::uint64_t total = 0;
    std::size_t len = sizeof(total);
    if (sysctlbyname("hw.memsize", &total, &len, nullptr, 0) == 0) {
      m.total_bytes = total;
    }

    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host_, HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm),
                          &count) == KERN_SUCCESS) {
      // Same "Memory Used" figure as Activity Monitor:
      // app memory + wired + compressed.
      const std::uint64_t page = vm_kernel_page_size;
      const std::uint64_t app = vm.internal_page_count > vm.purgeable_count
                                    ? vm.internal_page_count - vm.purgeable_count
                                    : 0;
      const std::uint64_t used =
          (app + vm.wire_count + vm.compressor_page_count) * page;
      m.available_bytes = used < m.total_bytes ? m.total_bytes - used : 0;
    }

    xsw_usage swap{};
    len = sizeof(swap);
    if (sysctlbyname("vm.swapusage", &swap, &len, nullptr, 0) == 0) {
      m.swap_total_bytes = swap.xsu_total;
      m.swap_used_bytes = swap.xsu_used;
    }
    return m;
  }

  std::vector<ProcessInfo> list_processes() override {
    std::vector<ProcessInfo> out;
    const int guess = proc_listallpids(nullptr, 0);
    if (guess <= 0) return out;
    std::vector<pid_t> pids(static_cast<std::size_t>(guess) + 64);
    const int n = proc_listallpids(
        pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (n <= 0) return out;
    pids.resize(static_cast<std::size_t>(n));

    out.reserve(pids.size());
    for (const pid_t pid : pids) {
      if (pid <= 0) continue;
      proc_taskinfo ti{};
      // Fails for other users' processes unless run as root; skip those.
      if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) !=
          static_cast<int>(sizeof(ti))) {
        continue;
      }
      char name[2 * MAXCOMLEN + 1] = {};
      proc_name(pid, name, sizeof(name));
      ProcessInfo p;
      p.pid = pid;
      p.name = name;
      p.name_truncated = std::strlen(name) >= 2 * MAXCOMLEN;
      p.rss_bytes = ti.pti_resident_size;
      // Task times are in Mach ticks (not nanoseconds on Apple Silicon).
      const double ns =
          static_cast<double>(ti.pti_total_user + ti.pti_total_system) *
          ticks_to_ns_;
      p.cpu_time_ms = static_cast<std::uint64_t>(ns / 1e6);
      out.push_back(std::move(p));
    }
    return out;
  }

  int foreground_pid() override { return -1; }
  int self_pid() override { return static_cast<int>(getpid()); }

  TrimResult trim(int) override {
    TrimResult r;
    r.ok = false;
    r.message = kMacTrimNote;
    return r;
  }

  void lower_own_priority() override {
    setpriority(PRIO_PROCESS, 0, 10);
    setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_PROCESS, IOPOL_THROTTLE);
  }

  SystemReport system_report() override {
    SystemReport r;
    r.os = "macOS";
    r.os_version = "macOS " + sysctl_string("kern.osproductversion");
    r.kernel = "Darwin " + sysctl_string("kern.osrelease");
    r.arch = sysctl_string("hw.machine");
    int translated = 0;
    std::size_t len = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &len, nullptr, 0) == 0 &&
        translated == 1) {
      r.arch = "arm64 (this build runs under Rosetta)";
    }
    r.model = sysctl_string("hw.model");
    r.cpu_name = sysctl_string("machdep.cpu.brand_string");
    int cpus = 0;
    len = sizeof(cpus);
    if (sysctlbyname("hw.logicalcpu", &cpus, &len, nullptr, 0) == 0) r.cpu_count = cpus;
    r.memory = memory_status();
    r.swap_managed_by_os = true;
    r.can_trim = can_trim();
    r.trim_note = trim_note();
    r.has_permission = geteuid() == 0;
    return r;
  }

 private:
  mach_port_t host_;
  double ticks_to_ns_ = 1.0;
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<MacPlatform>();
}

}  // namespace autoswap

#endif  // __APPLE__

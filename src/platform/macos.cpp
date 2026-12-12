// macOS backend. macOS gives no public way for one program to page out
// another program's memory, so trim() reports that and does nothing. Power
// and heat mode works: eco is the background state (PRIO_DARWIN_BG), the app
// in front comes from the window list, heat from thermal pressure, and watts
// from the battery controller.

#if defined(__APPLE__)

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/ps/IOPSKeys.h>
#include <errno.h>
#include <libkern/OSThermalNotification.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <sys/event.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_page_size.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <climits>
#include <cstdlib>
#include <cstring>

#include "autoswap/gate.h"
#include "autoswap/power.h"
#include "autoswap/platform.h"
#include "posix_detach.h"

namespace autoswap {

namespace {

const char* const kMacTrimNote =
    "macOS does not allow one app to push another app's memory to swap, so "
    "autoswap does not trim here; macOS compresses and swaps memory itself. "
    "Power and heat mode works.";

// Start time in microseconds since 1970; 0 when the process is gone.
std::uint64_t start_of(const proc_bsdinfo& b) {
  return static_cast<std::uint64_t>(b.pbi_start_tvsec) * 1000000ull +
         static_cast<std::uint64_t>(b.pbi_start_tvusec);
}

double cf_number(CFTypeRef v) {
  if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
  long long n = 0;
  CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberLongLongType, &n);
  return static_cast<double>(n);
}

// Whole-machine watts from the battery controller; -1 when unavailable.
double system_watts() {
  io_service_t svc = IOServiceGetMatchingService(
      MACH_PORT_NULL, IOServiceMatching("AppleSmartBattery"));
  if (!svc) return -1;
  double charger_mw = 0;
  CFTypeRef tele = IORegistryEntryCreateCFProperty(svc, CFSTR("PowerTelemetryData"),
                                                   kCFAllocatorDefault, 0);
  if (tele && CFGetTypeID(tele) == CFDictionaryGetTypeID()) {
    charger_mw = cf_number(CFDictionaryGetValue(static_cast<CFDictionaryRef>(tele),
                                                CFSTR("SystemPowerIn")));
  }
  if (tele) CFRelease(tele);
  CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR("Voltage"), kCFAllocatorDefault, 0);
  CFTypeRef a = IORegistryEntryCreateCFProperty(svc, CFSTR("InstantAmperage"),
                                                kCFAllocatorDefault, 0);
  const double mv = cf_number(v), ma = cf_number(a);  // InstantAmperage is signed
  if (v) CFRelease(v);
  if (a) CFRelease(a);
  IOObjectRelease(svc);
  return whole_machine_watts(charger_mw, mv, ma);
}

// Apple's own programs: apps wait on them (trustd checks certificates,
// WindowManager draws windows), so they are never slowed.
bool is_apple_path(const char* path) {
  for (const char* prefix : {"/System/", "/usr/libexec/", "/usr/sbin/", "/sbin/",
                             "/Library/Apple/"}) {
    if (std::strncmp(path, prefix, std::strlen(prefix)) == 0) return true;
  }
  return false;
}

bool has_battery_controller() {
  io_service_t svc = IOServiceGetMatchingService(
      MACH_PORT_NULL, IOServiceMatching("AppleSmartBattery"));
  if (!svc) return false;
  IOObjectRelease(svc);
  return true;
}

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
    thermal_ok_ = notify_register_check(kOSThermalNotificationPressureLevelName,
                                        &thermal_token_) == NOTIFY_STATUS_OK;
    battery_ = has_battery_controller();
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    ticks_to_ns_ = tb.denom == 0 ? 1.0
                                 : static_cast<double>(tb.numer) /
                                       static_cast<double>(tb.denom);
  }
  ~MacPlatform() override {
    mach_port_deallocate(mach_task_self(), host_);
    if (thermal_ok_) notify_cancel(thermal_token_);
  }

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
      proc_taskallinfo all{};
      // Fails for other users' processes unless run as root; skip those.
      if (proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, &all, sizeof(all)) !=
          static_cast<int>(sizeof(all))) {
        continue;
      }
      const proc_taskinfo& ti = all.ptinfo;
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
      p.ppid = static_cast<int>(all.pbsd.pbi_ppid);
      p.start_time = start_of(all.pbsd);
      p.own = all.pbsd.pbi_uid == getuid();
      char path[PROC_PIDPATHINFO_MAXSIZE];
      if (proc_pidpath(pid, path, sizeof(path)) > 0) p.os_process = is_apple_path(path);
      rusage_info_v2 ru{};
      if (proc_pid_rusage(pid, RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t*>(&ru)) == 0) {
        p.io_bytes = ru.ri_diskio_bytesread + ru.ri_diskio_byteswritten;
      }
      out.push_back(std::move(p));
    }
    return out;
  }

  // Owner of the frontmost normal window (layer 0). Owner pids need no
  // screen-recording permission; only window titles would.
  int foreground_pid() override {
    CFArrayRef list = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
        kCGNullWindowID);
    if (!list) return kForegroundUnknown;
    int pid = kForegroundUnknown;
    for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
      const auto w = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, i));
      int layer = -1, owner = -1;
      double alpha = 1;
      if (const void* v = CFDictionaryGetValue(w, kCGWindowLayer)) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberIntType, &layer);
      }
      if (const void* v = CFDictionaryGetValue(w, kCGWindowAlpha)) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberDoubleType, &alpha);
      }
      if (const void* v = CFDictionaryGetValue(w, kCGWindowOwnerPID)) {
        CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberIntType, &owner);
      }
      if (layer == 0 && alpha > 0 && owner > 0) {
        pid = owner;
        break;
      }
    }
    CFRelease(list);
    return pid;
  }
  int self_pid() override { return static_cast<int>(getpid()); }

  TrimResult trim(int) override {
    TrimResult r;
    r.ok = false;
    r.message = kMacTrimNote;
    return r;
  }

  FeatureSupport support(Feature f) override {
    switch (f) {
      case Feature::Foreground:
        return {true, "front window from the window list"};
      case Feature::Eco:
        return {true, "background mode (lowest CPU priority, slower disk; "
                      "connections opened later are slowed too)"};
      case Feature::HotLimit:
        return {false, "background mode is already the strongest slowdown"};
      case Feature::Boost:
        return {false, "macOS already raises the app in front"};
      case Feature::Freeze:
        return {false, "macOS App Nap already pauses hidden apps"};
      case Feature::Heat:
        if (thermal_ok_) return {true, "macOS thermal pressure"};
        return {false, "thermal pressure is not available"};
      case Feature::PowerMeter:
        if (battery_) return {true, "whole-machine watts from the battery controller"};
        return {false, "this Mac has no battery controller to read watts from"};
      case Feature::Busy:
        if (__builtin_available(macOS 14.0, *)) {
          return {true, "sees apps playing sound or using the microphone"};
        }
        return {false, "needs macOS 14 or newer to see which app plays sound"};
    }
    return {false, "not supported here"};
  }

  CpuTimes cpu_times() override {
    host_cpu_load_info_data_t load{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    CpuTimes t;
    if (host_statistics(host_, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load),
                        &count) != KERN_SUCCESS) {
      return t;
    }
    const std::uint64_t user = load.cpu_ticks[CPU_STATE_USER];
    const std::uint64_t sys = load.cpu_ticks[CPU_STATE_SYSTEM];
    const std::uint64_t nice = load.cpu_ticks[CPU_STATE_NICE];
    const std::uint64_t idle = load.cpu_ticks[CPU_STATE_IDLE];
    t.busy = user + sys + nice;
    t.total = t.busy + idle;
    return t;
  }

  PowerSource power_source() override {
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (!blob) return PowerSource::Unknown;
    PowerSource out = PowerSource::Unknown;
    if (CFStringRef type = IOPSGetProvidingPowerSourceType(blob)) {
      if (CFStringCompare(type, CFSTR(kIOPMACPowerKey), 0) == kCFCompareEqualTo) {
        out = PowerSource::Charger;
      } else if (CFStringCompare(type, CFSTR(kIOPMBatteryPowerKey), 0) == kCFCompareEqualTo) {
        out = PowerSource::Battery;
      }
    }
    CFRelease(blob);
    return out;
  }

  HeatLevel heat_level() override {
    if (!thermal_ok_) return HeatLevel::Unknown;
    std::uint64_t state = 0;
    if (notify_get_state(thermal_token_, &state) != NOTIFY_STATUS_OK) {
      return HeatLevel::Unknown;
    }
    return heat_from_pressure(static_cast<int>(state));
  }

  PowerReading power_reading() override {
    PowerReading r;
    r.system_watts = system_watts();
    r.heat = heat_level();
    r.source = power_source();
    return r;
  }

  std::vector<int> busy_pids(const std::vector<int>& candidates) override {
    std::vector<int> out;
    if (__builtin_available(macOS 14.0, *)) {
      AudioObjectPropertyAddress list_addr = {kAudioHardwarePropertyProcessObjectList,
                                              kAudioObjectPropertyScopeGlobal,
                                              kAudioObjectPropertyElementMain};
      UInt32 size = 0;
      if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &list_addr, 0, nullptr,
                                         &size) != noErr ||
          size == 0) {
        return out;
      }
      std::vector<AudioObjectID> objs(size / sizeof(AudioObjectID));
      if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &list_addr, 0, nullptr, &size,
                                     objs.data()) != noErr) {
        return out;
      }
      objs.resize(size / sizeof(AudioObjectID));
      auto get_u32 = [](AudioObjectID obj, AudioObjectPropertySelector sel, UInt32& v) {
        AudioObjectPropertyAddress a = {sel, kAudioObjectPropertyScopeGlobal,
                                        kAudioObjectPropertyElementMain};
        UInt32 sz = sizeof(v);
        return AudioObjectGetPropertyData(obj, &a, 0, nullptr, &sz, &v) == noErr;
      };
      for (AudioObjectID obj : objs) {
        pid_t pid = -1;
        AudioObjectPropertyAddress pa = {kAudioProcessPropertyPID,
                                         kAudioObjectPropertyScopeGlobal,
                                         kAudioObjectPropertyElementMain};
        UInt32 sz = sizeof(pid);
        if (AudioObjectGetPropertyData(obj, &pa, 0, nullptr, &sz, &pid) != noErr) continue;
        UInt32 out_on = 0, in_on = 0;
        get_u32(obj, kAudioProcessPropertyIsRunningOutput, out_on);
        get_u32(obj, kAudioProcessPropertyIsRunningInput, in_on);
        if (!out_on && !in_on) continue;
        for (int c : candidates) {
          if (c == pid) out.push_back(c);
        }
      }
    }
    return out;
  }

  bool apply(const ProcessInfo& p, ChangeKind kind, Change& out,
             std::string& error) override {
    switch (kind) {
      case ChangeKind::Eco: {
        // Already in background mode by its own choice (browsers do this for
        // hidden tabs): leave it, so undoing later cannot override the app.
        proc_taskinfo ti{};
        if (proc_pidinfo(p.pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) ==
                static_cast<int>(sizeof(ti)) &&
            ti.pti_priority <= 4) {
          out.undo = "none";
          return true;
        }
        if (setpriority(PRIO_DARWIN_PROCESS, p.pid, PRIO_DARWIN_BG) != 0) {
          error = errno == EPERM ? "not allowed (another user's app)" : std::strerror(errno);
          return false;
        }
        out.undo = "bg";
        return true;
      }
      case ChangeKind::EcoHot:
        out.undo = "none";  // background mode is already the strongest
        return true;
      case ChangeKind::Boost:
      case ChangeKind::Freeze:
        break;
    }
    error = "not supported on macOS";
    return false;
  }

  bool restore(const Change& c, std::string& error) override {
    if (c.kind != ChangeKind::Eco || c.undo != "bg") return true;
    // Only the same process (pid not reused) and only the user's own.
    proc_bsdinfo b{};
    if (proc_pidinfo(c.pid, PROC_PIDTBSDINFO, 0, &b, sizeof(b)) != static_cast<int>(sizeof(b)) ||
        start_of(b) != c.start_time || b.pbi_uid != getuid()) {
      return true;
    }
    if (setpriority(PRIO_DARWIN_PROCESS, c.pid, 0) == 0 || errno == ESRCH) return true;
    error = std::strerror(errno);
    return false;
  }

  std::uint64_t start_time_of(int pid) override {
    proc_bsdinfo b{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &b, sizeof(b)) != static_cast<int>(sizeof(b))) {
      return 0;
    }
    return start_of(b);
  }

  // Microseconds since 1970, the unit of start_of().
  std::uint64_t now_stamp() override {
    timeval tv{};
    gettimeofday(&tv, nullptr);
    return static_cast<std::uint64_t>(tv.tv_sec) * 1000000ull +
           static_cast<std::uint64_t>(tv.tv_usec);
  }

  bool wait_for_exit(int pid) override {
    const int kq = kqueue();
    if (kq < 0) return false;
    struct kevent ev;
    EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    if (kevent(kq, &ev, 1, nullptr, 0, nullptr) != 0) {
      const bool gone = errno == ESRCH;
      close(kq);
      return gone;
    }
    struct kevent got;
    int n;
    do {
      n = kevent(kq, nullptr, 0, &got, 1, nullptr);
    } while (n < 0 && errno == EINTR);
    close(kq);
    return n > 0;
  }

  std::string self_exe_path() override {
    char buf[PATH_MAX];
    std::uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) return {};
    char real[PATH_MAX];
    return realpath(buf, real) ? std::string(real) : std::string(buf);
  }

  bool spawn_detached(const std::vector<std::string>& argv) override {
    return posix_spawn_detached(argv);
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
    fill_features(*this, r);
    return r;
  }

 private:
  mach_port_t host_;
  int thermal_token_ = 0;
  bool thermal_ok_ = false;
  bool battery_ = false;
  double ticks_to_ns_ = 1.0;
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<MacPlatform>();
}

}  // namespace autoswap

#endif  // __APPLE__

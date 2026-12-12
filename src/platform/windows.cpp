// Windows backend. Trimming uses EmptyWorkingSet: the app's pages leave RAM
// for the standby list and, when RAM is needed, the pagefile. This is the
// same mechanism Windows uses itself, aimed at idle background apps only.
//
// Power and heat mode: eco is EcoQoS (Task Manager's "Efficiency mode")
// plus below-normal priority, boost is above-normal priority, freeze is
// NtSuspendProcess, sound and microphone use come from WASAPI audio sessions
// and camera use from the privacy consent store. Windows has no public CPU
// temperature API, so heat is read from the CPU slowing itself down.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h must come first.
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <powrprof.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <winioctl.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

#include "autoswap/gate.h"
#include "autoswap/platform.h"
#include "autoswap/sysinfo.h"
#include "autoswap/win_parse.h"

#if defined(_MSC_VER)
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace autoswap {

namespace {

std::string utf8(const wchar_t* w) {
  const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return {};
  std::string s(static_cast<std::size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
  return s;
}

std::uint64_t filetime_ms(const FILETIME& ft) {
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return u.QuadPart / 10000ull;  // 100 ns units -> ms
}

std::uint64_t filetime_raw(const FILETIME& ft) {
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return u.QuadPart;
}

std::wstring widen(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  if (n <= 1) return {};
  std::wstring w(static_cast<std::size_t>(n - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
  return w;
}

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// Not in the SDK headers; documented with CallNtPowerInformation.
struct ProcessorPowerInfo {
  ULONG Number;
  ULONG MaxMhz;
  ULONG CurrentMhz;
  ULONG MhzLimit;
  ULONG MaxIdleState;
  ULONG CurrentIdleState;
};

// COM ids for WASAPI, spelled out so every toolchain builds them alike.
const GUID kClsidDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C,
                                     {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID kIidDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35,
                                   {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const GUID kIidSessionManager2 = {0x77AA99A0, 0x1BD6, 0x484F,
                                  {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};
const GUID kIidSessionControl2 = {0xBFB7FF88, 0x7239, 0x4FC9,
                                  {0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D}};

template <class T>
void release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

using NtProcessFn = LONG(NTAPI*)(HANDLE);

NtProcessFn ntdll_fn(const char* name) {
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  if (!ntdll) return nullptr;
  FARPROC f = GetProcAddress(ntdll, name);
  return f ? reinterpret_cast<NtProcessFn>(reinterpret_cast<void*>(f)) : nullptr;
}

std::uint64_t working_set(HANDLE h) {
  PROCESS_MEMORY_COUNTERS pmc{};
  pmc.cb = sizeof(pmc);
  if (!GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) return 0;
  return pmc.WorkingSetSize;
}

// Some protected processes refuse PROCESS_VM_READ; retry without it.
HANDLE open_process(DWORD pid, DWORD extra_access) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ |
                             extra_access,
                         FALSE, pid);
  if (!h) {
    h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | extra_access, FALSE, pid);
  }
  return h;
}

std::string reg_string(const wchar_t* key, const wchar_t* value) {
  DWORD size = 0;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, nullptr,
                   &size) != ERROR_SUCCESS ||
      size == 0) {
    return "";
  }
  std::vector<wchar_t> buf(size / sizeof(wchar_t) + 1, L'\0');
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr,
                   buf.data(), &size) != ERROR_SUCCESS) {
    return "";
  }
  std::string s = utf8(buf.data());
  const auto end = s.find_last_not_of(' ');
  return end == std::string::npos ? "" : s.substr(0, end + 1);
}

std::vector<std::string> reg_multi_string(const wchar_t* key, const wchar_t* value) {
  std::vector<std::string> out;
  DWORD size = 0;
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr,
                   nullptr, &size) != ERROR_SUCCESS ||
      size == 0) {
    return out;
  }
  std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2, L'\0');
  if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr,
                   buf.data(), &size) != ERROR_SUCCESS) {
    return out;
  }
  for (const wchar_t* p = buf.data(); *p; p += std::wcslen(p) + 1) {
    out.push_back(utf8(p));
  }
  return out;
}

// NVMe, SSD or hard disk behind a drive letter. Needs no admin rights.
DiskKind drive_kind(char letter) {
  wchar_t path[] = L"\\\\.\\X:";
  path[4] = static_cast<wchar_t>(letter);
  HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return DiskKind::Unknown;

  DiskKind kind = DiskKind::Unknown;
  STORAGE_PROPERTY_QUERY q{};
  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyStandardQuery;
  alignas(STORAGE_DEVICE_DESCRIPTOR) BYTE buf[1024] = {};
  DWORD got = 0;
  if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf,
                      sizeof(buf), &got, nullptr) &&
      got >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
    const auto* d = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(buf);
    const int kBusTypeNvme = 17;
    if (static_cast<int>(d->BusType) == kBusTypeNvme) kind = DiskKind::Nvme;
  }
  if (kind == DiskKind::Unknown) {
    q.PropertyId = StorageDeviceSeekPenaltyProperty;
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &seek,
                        sizeof(seek), &got, nullptr) &&
        got >= sizeof(seek)) {
      kind = seek.IncursSeekPenalty ? DiskKind::Hdd : DiskKind::Ssd;
    }
  }
  CloseHandle(h);
  return kind;
}

bool is_elevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION elevation{};
  DWORD size = 0;
  const bool ok = GetTokenInformation(token, TokenElevation, &elevation,
                                      sizeof(elevation), &size) &&
                  elevation.TokenIsElevated != 0;
  CloseHandle(token);
  return ok;
}

// Exe paths of desktop apps using the camera or microphone right now
// (LastUsedTimeStop is 0 while in use), lower-case.
std::vector<std::string> capability_users(const wchar_t* capability) {
  std::vector<std::string> out;
  std::wstring path = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager"
                      L"\\ConsentStore\\";
  path += capability;
  path += L"\\NonPackaged";
  HKEY key;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
    return out;
  }
  wchar_t name[512];
  for (DWORD i = 0;; ++i) {
    DWORD len = 512;
    if (RegEnumKeyExW(key, i, name, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
      break;
    }
    ULONGLONG stop = 1;
    DWORD size = sizeof(stop);
    if (RegGetValueW(key, name, L"LastUsedTimeStop", RRF_RT_REG_QWORD, nullptr, &stop, &size) ==
            ERROR_SUCCESS &&
        stop == 0) {
      out.push_back(lower(consent_store_key_to_path(utf8(name))));
    }
  }
  RegCloseKey(key);
  return out;
}

std::string image_path(HANDLE h) {
  wchar_t buf[MAX_PATH * 2];
  DWORD len = MAX_PATH * 2;
  return QueryFullProcessImageNameW(h, 0, buf, &len) ? utf8(buf) : std::string();
}

class WindowsPlatform : public Platform {
 public:
  WindowsPlatform() {
    com_ok_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    HANDLE token;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
      own_sid_ = token_user(token);
      CloseHandle(token);
    }
    wchar_t win[MAX_PATH];
    if (GetWindowsDirectoryW(win, MAX_PATH)) windows_dir_ = lower(utf8(win)) + "\\";
    suspend_ = ntdll_fn("NtSuspendProcess");
    resume_ = ntdll_fn("NtResumeProcess");
  }
  ~WindowsPlatform() override {
    if (com_ok_) CoUninitialize();
  }

  std::string name() const override { return "Windows"; }
  bool can_trim() const override { return true; }

  std::string trim_note() const override {
    return "Uses EmptyWorkingSet. Keep the pagefile on your NVMe drive. Run "
           "from an Administrator terminal to also trim apps that run as "
           "Administrator.";
  }

  MemoryStatus memory_status() override {
    MemoryStatus m;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return m;
    m.total_bytes = ms.ullTotalPhys;
    m.available_bytes = ms.ullAvailPhys;
    // Windows reports a commit limit (RAM + pagefile), not pagefile use
    // directly; commit charge beyond what sits in RAM approximates it.
    m.swap_total_bytes =
        ms.ullTotalPageFile > ms.ullTotalPhys ? ms.ullTotalPageFile - ms.ullTotalPhys : 0;
    const std::uint64_t commit_used = ms.ullTotalPageFile - ms.ullAvailPageFile;
    const std::uint64_t ram_used = ms.ullTotalPhys - ms.ullAvailPhys;
    m.swap_used_bytes = commit_used > ram_used
                            ? std::min(commit_used - ram_used, m.swap_total_bytes)
                            : 0;
    return m;
  }

  std::vector<ProcessInfo> list_processes() override {
    std::vector<ProcessInfo> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
      do {
        ProcessInfo p;
        p.pid = static_cast<int>(pe.th32ProcessID);
        p.name = utf8(pe.szExeFile);
        p.ppid = static_cast<int>(pe.th32ParentProcessID);
        p.own = false;
        if (HANDLE h = open_process(pe.th32ProcessID, 0)) {
          p.rss_bytes = working_set(h);
          FILETIME created, exited, kernel, user;
          if (GetProcessTimes(h, &created, &exited, &kernel, &user)) {
            p.cpu_time_ms = filetime_ms(kernel) + filetime_ms(user);
            p.start_time = filetime_raw(created);
          }
          IO_COUNTERS io{};
          if (GetProcessIoCounters(h, &io)) {
            p.io_bytes = io.ReadTransferCount + io.WriteTransferCount + io.OtherTransferCount;
          }
          const std::string exe = lower(image_path(h));
          p.os_process = !windows_dir_.empty() && exe.rfind(windows_dir_, 0) == 0;
          HANDLE token;
          if (!own_sid_.empty() && OpenProcessToken(h, TOKEN_QUERY, &token)) {
            p.own = token_user(token) == own_sid_;
            CloseHandle(token);
          }
          CloseHandle(h);
        }
        out.push_back(std::move(p));
      } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
  }

  int foreground_pid() override {
    HWND w = GetForegroundWindow();
    if (!w) return kForegroundUnknown;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    // A frozen app's window is replaced by a "not responding" ghost owned
    // by Windows; the user clicked a frozen app, so thaw everything.
    if (std::wcscmp(cls, L"Ghost") == 0) return kForegroundGhost;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (!pid) return kForegroundUnknown;
    // Store apps draw inside ApplicationFrameHost; the app is the owner of
    // the child window that belongs to another process.
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
      const std::string exe = lower(image_path(h));
      CloseHandle(h);
      const std::string host = "applicationframehost.exe";
      if (exe.size() >= host.size() &&
          exe.compare(exe.size() - host.size(), host.size(), host) == 0) {
        std::pair<DWORD, DWORD> search{pid, 0};
        EnumChildWindows(
            w,
            [](HWND child, LPARAM lp) -> BOOL {
              auto* s = reinterpret_cast<std::pair<DWORD, DWORD>*>(lp);
              DWORD owner = 0;
              GetWindowThreadProcessId(child, &owner);
              if (owner && owner != s->first) {
                s->second = owner;
                return FALSE;
              }
              return TRUE;
            },
            reinterpret_cast<LPARAM>(&search));
        if (search.second) pid = search.second;
      }
    }
    return static_cast<int>(pid);
  }

  int self_pid() override { return static_cast<int>(GetCurrentProcessId()); }

  TrimResult trim(int pid) override {
    TrimResult r;
    HANDLE h = open_process(static_cast<DWORD>(pid), PROCESS_SET_QUOTA);
    if (!h) {
      const DWORD err = GetLastError();
      r.message = err == ERROR_ACCESS_DENIED
                      ? "access denied: run autoswap from an Administrator terminal"
                      : "cannot open process (error " + std::to_string(err) + ")";
      return r;
    }
    r.bytes_before = working_set(h);
    if (EmptyWorkingSet(h)) {
      r.ok = true;
    } else {
      r.message = "EmptyWorkingSet failed (error " +
                  std::to_string(GetLastError()) + ")";
    }
    r.bytes_after = working_set(h);
    CloseHandle(h);
    return r;
  }

  void lower_own_priority() override {
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  }

  FeatureSupport support(Feature f) override {
    switch (f) {
      case Feature::Foreground: return {true, "front window"};
      case Feature::Eco:
        return {true, "Efficiency mode (EcoQoS) and below-normal priority"};
      case Feature::HotLimit: return {true, "idle priority for background apps when hot"};
      case Feature::Boost: return {true, "above-normal priority for the app in use"};
      case Feature::Freeze: return {true, "suspends apps idle in the background"};
      case Feature::Heat:
        return {true, "Windows has no public temperature API; autoswap watches for "
                      "the CPU slowing itself down to cool off"};
      case Feature::PowerMeter: {
        SYSTEM_BATTERY_STATE b{};
        if (CallNtPowerInformation(SystemBatteryState, nullptr, 0, &b, sizeof(b)) == 0 &&
            b.BatteryPresent) {
          return {true, "battery draw (on battery only)"};
        }
        return {false, "no battery to read watts from"};
      }
      case Feature::Busy:
        return {true, "sees apps playing sound or using the microphone or camera"};
    }
    return {false, "not supported here"};
  }

  CpuTimes cpu_times() override {
    FILETIME idle, kernel, user;
    CpuTimes t;
    if (!GetSystemTimes(&idle, &kernel, &user)) return t;
    t.total = filetime_raw(kernel) + filetime_raw(user);  // kernel includes idle
    const std::uint64_t i = filetime_raw(idle);
    t.busy = t.total > i ? t.total - i : 0;
    return t;
  }

  PowerSource power_source() override {
    SYSTEM_POWER_STATUS s{};
    if (!GetSystemPowerStatus(&s)) return PowerSource::Unknown;
    if (s.ACLineStatus == 1) return PowerSource::Charger;
    if (s.ACLineStatus == 0) return PowerSource::Battery;
    return PowerSource::Unknown;
  }

  HeatLevel heat_level() override {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    std::vector<ProcessorPowerInfo> info(si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1);
    if (CallNtPowerInformation(ProcessorInformation, nullptr, 0, info.data(),
                               static_cast<ULONG>(info.size() * sizeof(ProcessorPowerInfo))) != 0) {
      return HeatLevel::Unknown;
    }
    double cur = 0, max = 0;
    for (const auto& p : info) {
      cur += p.CurrentMhz;
      max += p.MaxMhz;
    }
    const CpuTimes now = cpu_times();
    const double busy = have_heat_cpu_ ? cpu_percent_between(heat_cpu_, now) : 0.0;
    heat_cpu_ = now;
    have_heat_cpu_ = true;
    return clock_.update(cur, max, busy);
  }

  PowerReading power_reading() override {
    PowerReading r;
    r.heat = heat_level();
    r.source = power_source();
    SYSTEM_BATTERY_STATE b{};
    if (CallNtPowerInformation(SystemBatteryState, nullptr, 0, &b, sizeof(b)) == 0 &&
        b.BatteryPresent && b.Discharging && b.Rate != 0x80000000UL /*unknown rate*/) {
      const long rate = static_cast<long>(b.Rate);  // mW, negative while discharging
      r.system_watts = (rate < 0 ? -rate : rate) / 1000.0;
    }
    return r;
  }

  std::vector<int> busy_pids(const std::vector<int>& candidates) override {
    std::vector<int> playing = audio_session_pids();
    std::vector<std::string> using_device = capability_users(L"webcam");
    const auto mic = capability_users(L"microphone");
    using_device.insert(using_device.end(), mic.begin(), mic.end());
    std::vector<int> out;
    for (int pid : candidates) {
      bool busy = std::find(playing.begin(), playing.end(), pid) != playing.end();
      if (!busy && !using_device.empty()) {
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                   static_cast<DWORD>(pid))) {
          const std::string exe = lower(image_path(h));
          CloseHandle(h);
          busy = std::find(using_device.begin(), using_device.end(), exe) != using_device.end();
        }
      }
      if (busy) out.push_back(pid);
    }
    return out;
  }

  bool apply(const ProcessInfo& p, ChangeKind kind, Change& out,
             std::string& error) override {
    const DWORD access = PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION |
                         (kind == ChangeKind::Freeze ? PROCESS_SUSPEND_RESUME : 0);
    HANDLE h = OpenProcess(access, FALSE, static_cast<DWORD>(p.pid));
    if (!h) {
      error = GetLastError() == ERROR_ACCESS_DENIED
                  ? "access denied (an Administrator or system app?)"
                  : "cannot open process (error " + std::to_string(GetLastError()) + ")";
      return false;
    }
    bool ok = false;
    const DWORD prev = GetPriorityClass(h);
    switch (kind) {
      case ChangeKind::Eco: {
        // An app that already chose Efficiency mode keeps its own setting,
        // so undoing later cannot override it.
        PROCESS_POWER_THROTTLING_STATE now{};
        now.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        const bool already =
            GetProcessInformation(h, ProcessPowerThrottling, &now, sizeof(now)) &&
            (now.ControlMask & now.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED);
        PROCESS_POWER_THROTTLING_STATE st{};
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        st.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        const bool eco =
            !already && SetProcessInformation(h, ProcessPowerThrottling, &st, sizeof(st)) != 0;
        const bool lowered = prev == NORMAL_PRIORITY_CLASS &&
                             SetPriorityClass(h, BELOW_NORMAL_PRIORITY_CLASS);
        ok = eco || lowered || already;
        out.undo = std::string("eco=") + (eco ? "1" : "0") +
                   (lowered ? ";pc=" + std::to_string(prev) : "");
        break;
      }
      case ChangeKind::EcoHot:
        ok = SetPriorityClass(h, IDLE_PRIORITY_CLASS) != 0;
        out.undo = "pc=" + std::to_string(prev);
        break;
      case ChangeKind::Boost:
        if (prev != NORMAL_PRIORITY_CLASS) {
          error = "already runs at its own priority";
          break;
        }
        ok = SetPriorityClass(h, ABOVE_NORMAL_PRIORITY_CLASS) != 0;
        out.undo = "pc=" + std::to_string(prev);
        break;
      case ChangeKind::Freeze:
        ok = suspend_ && suspend_(h) >= 0;
        out.undo = "suspended";
        break;
    }
    if (!ok && error.empty()) error = "Windows refused (error " + std::to_string(GetLastError()) + ")";
    CloseHandle(h);
    return ok;
  }

  // Undo records come from a state file: act only on the same process (its
  // creation time matches, so the pid was not reused) owned by this user,
  // through that one handle, and only with safe values.
  bool restore(const Change& c, std::string& error) override {
    const DWORD access = PROCESS_QUERY_LIMITED_INFORMATION |
                         (c.kind == ChangeKind::Freeze ? PROCESS_SUSPEND_RESUME
                                                       : PROCESS_SET_INFORMATION);
    HANDLE h = OpenProcess(access, FALSE, static_cast<DWORD>(c.pid));
    if (!h) {
      if (GetLastError() == ERROR_INVALID_PARAMETER) return true;  // gone
      error = "cannot open process (error " + std::to_string(GetLastError()) + ")";
      return false;
    }
    FILETIME created, exited, kernel, user;
    bool same = GetProcessTimes(h, &created, &exited, &kernel, &user) &&
                filetime_raw(created) == c.start_time;
    HANDLE token;
    if (same && OpenProcessToken(h, TOKEN_QUERY, &token)) {
      same = token_user(token) == own_sid_;
      CloseHandle(token);
    }
    if (!same) {
      CloseHandle(h);
      return true;  // not that process any more: nothing of ours to undo
    }
    bool ok = true;
    if (c.undo.find("eco=1") != std::string::npos) {
      PROCESS_POWER_THROTTLING_STATE st{};
      st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;  // masks 0: Windows decides
      ok = SetProcessInformation(h, ProcessPowerThrottling, &st, sizeof(st)) != 0 && ok;
    }
    const auto pc = c.undo.find("pc=");
    if (pc != std::string::npos) {
      const DWORD prev = static_cast<DWORD>(std::strtoul(c.undo.c_str() + pc + 3, nullptr, 10));
      if (!allowed_priority_class(prev)) {
        CloseHandle(h);
        error = "bad undo record";
        return false;
      }
      ok = SetPriorityClass(h, prev) != 0 && ok;
    }
    if (c.undo == "suspended") ok = resume_ && resume_(h) >= 0;
    if (!ok) error = "Windows refused (error " + std::to_string(GetLastError()) + ")";
    CloseHandle(h);
    return ok;
  }

  std::uint64_t start_time_of(int pid) override {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return 0;
    std::uint64_t start = 0;
    DWORD code = 0;
    FILETIME created, exited, kernel, user;
    if (GetExitCodeProcess(h, &code) && code == STILL_ACTIVE &&
        GetProcessTimes(h, &created, &exited, &kernel, &user)) {
      start = filetime_raw(created);
    }
    CloseHandle(h);
    return start;
  }

  // 100 ns units since 1601, the unit of process creation times.
  std::uint64_t now_stamp() override {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return filetime_raw(ft);
  }

  bool wait_for_exit(int pid) override {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!h) return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool done = WaitForSingleObject(h, INFINITE) == WAIT_OBJECT_0;
    CloseHandle(h);
    return done;
  }

  std::string self_exe_path() override {
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
    return n ? utf8(buf) : std::string();
  }

  bool spawn_detached(const std::vector<std::string>& argv) override {
    if (argv.empty()) return false;
    std::wstring cmd = widen(windows_command_line(argv));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // Break away from a job (Task Scheduler runs tasks in one) so the guard
    // is not ended together with autoswap; not every job allows it.
    const DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi) &&
        !CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si,
                        &pi)) {
      return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
  }

  SystemReport system_report() override {
    SystemReport r;
    r.os = "Windows";

    // RtlGetVersion gives the real version; GetVersionEx can report an
    // older one to programs without a compatibility manifest.
    RTL_OSVERSIONINFOW vi{};
    vi.dwOSVersionInfoSize = sizeof(vi);
    using RtlGetVersionFn = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
      if (FARPROC proc = GetProcAddress(ntdll, "RtlGetVersion")) {
        reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(proc))(&vi);
      }
    }
    const DWORD build = vi.dwBuildNumber;
    std::string name = "Windows";
    if (vi.dwMajorVersion == 10) {
      name = build >= 22000 ? "Windows 11" : "Windows 10";
    } else if (vi.dwMajorVersion != 0) {
      name = "Windows " + std::to_string(vi.dwMajorVersion) + "." +
             std::to_string(vi.dwMinorVersion);
    }
    r.os_version = name + " (build " + std::to_string(build) + ")";
    r.kernel = std::to_string(vi.dwMajorVersion) + "." +
               std::to_string(vi.dwMinorVersion) + "." + std::to_string(build);

    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    switch (si.wProcessorArchitecture) {
      case 9: r.arch = "x86_64"; break;   // PROCESSOR_ARCHITECTURE_AMD64
      case 12: r.arch = "arm64"; break;   // PROCESSOR_ARCHITECTURE_ARM64
      case 0: r.arch = "x86"; break;      // PROCESSOR_ARCHITECTURE_INTEL
      default: r.arch = "unknown"; break;
    }
    r.cpu_count = static_cast<int>(si.dwNumberOfProcessors);
    r.model = reg_string(L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName");
    r.cpu_name = reg_string(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                            L"ProcessorNameString");
    r.memory = memory_status();

    for (const auto& entry : reg_multi_string(
             L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management",
             L"ExistingPageFiles")) {
      SwapArea a;
      a.where = entry.compare(0, 4, "\\??\\") == 0 ? entry.substr(4) : entry;
      if (const char letter = pagefile_drive_letter(entry)) {
        a.device = std::string(1, letter) + ":";
        a.kind = drive_kind(letter);
      }
      r.swap_areas.push_back(a);
    }
    if (r.swap_areas.size() == 1) r.swap_areas[0].size_bytes = r.memory.swap_total_bytes;

    r.can_trim = can_trim();
    r.trim_note = trim_note();
    r.has_permission = is_elevated();
    fill_features(*this, r);
    return r;
  }

 private:
  static std::string token_user(HANDLE token) {
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<BYTE> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) return {};
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.data());
    const DWORD len = GetLengthSid(tu->User.Sid);
    return std::string(reinterpret_cast<const char*>(tu->User.Sid), len);
  }

  // Processes with an active WASAPI session on any playback or recording
  // device: playing sound, or using the microphone.
  std::vector<int> audio_session_pids() {
    std::vector<int> out;
    if (!com_ok_) return out;
    IMMDeviceEnumerator* en = nullptr;
    IMMDeviceCollection* devices = nullptr;
    if (FAILED(CoCreateInstance(kClsidDeviceEnumerator, nullptr, CLSCTX_ALL,
                                kIidDeviceEnumerator, reinterpret_cast<void**>(&en))) ||
        FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &devices))) {
      release(en);
      return out;
    }
    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
      IMMDevice* dev = nullptr;
      IAudioSessionManager2* mgr = nullptr;
      IAudioSessionEnumerator* sessions = nullptr;
      if (SUCCEEDED(devices->Item(i, &dev)) &&
          SUCCEEDED(dev->Activate(kIidSessionManager2, CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&mgr))) &&
          SUCCEEDED(mgr->GetSessionEnumerator(&sessions))) {
        int n = 0;
        sessions->GetCount(&n);
        for (int j = 0; j < n; ++j) {
          IAudioSessionControl* ctl = nullptr;
          IAudioSessionControl2* ctl2 = nullptr;
          AudioSessionState state = AudioSessionStateInactive;
          DWORD pid = 0;
          if (SUCCEEDED(sessions->GetSession(j, &ctl)) && SUCCEEDED(ctl->GetState(&state)) &&
              state == AudioSessionStateActive &&
              SUCCEEDED(ctl->QueryInterface(kIidSessionControl2,
                                            reinterpret_cast<void**>(&ctl2))) &&
              SUCCEEDED(ctl2->GetProcessId(&pid)) && pid) {
            out.push_back(static_cast<int>(pid));
          }
          release(ctl2);
          release(ctl);
        }
      }
      release(sessions);
      release(mgr);
      release(dev);
    }
    release(devices);
    release(en);
    return out;
  }

  bool com_ok_ = false;
  std::string own_sid_;
  std::string windows_dir_;  // "c:\\windows\\": OS components live here
  NtProcessFn suspend_ = nullptr;
  NtProcessFn resume_ = nullptr;
  ClockThrottleDetector clock_;
  CpuTimes heat_cpu_;
  bool have_heat_cpu_ = false;
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<WindowsPlatform>();
}

}  // namespace autoswap

#endif  // _WIN32

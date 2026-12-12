// Windows backend. Trimming uses EmptyWorkingSet: the app's pages leave RAM
// for the standby list and, when RAM is needed, the pagefile. This is the
// same mechanism Windows uses itself, aimed at idle background apps only.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h must come first.
#include <psapi.h>
#include <tlhelp32.h>
#include <winioctl.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

#include "autoswap/platform.h"
#include "autoswap/sysinfo.h"

#if defined(_MSC_VER)
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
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

class WindowsPlatform : public Platform {
 public:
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
        if (HANDLE h = open_process(pe.th32ProcessID, 0)) {
          p.rss_bytes = working_set(h);
          FILETIME created, exited, kernel, user;
          if (GetProcessTimes(h, &created, &exited, &kernel, &user)) {
            p.cpu_time_ms = filetime_ms(kernel) + filetime_ms(user);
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
    if (!w) return -1;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid ? static_cast<int>(pid) : -1;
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
    return r;
  }
};

}  // namespace

std::unique_ptr<Platform> make_platform() {
  return std::make_unique<WindowsPlatform>();
}

}  // namespace autoswap

#endif  // _WIN32

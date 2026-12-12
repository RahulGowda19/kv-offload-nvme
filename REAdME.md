# kv-offload-nvme · `autoswap`

**Keep the app you are using fast when RAM runs out.** `autoswap` is a small
background program, written in C++ and built with clang. It watches your RAM. When RAM gets
tight, it pushes **idle background apps** out to swap on your NVMe SSD. The app
in front of you (a game, your editor, a local LLM server) keeps its memory and
does not stutter.

It started as a way to run long-context LLMs on 8–16 GB machines. The same idea
works for gaming, coding and everyday multitasking.

| | Windows | Linux | macOS |
| :-- | :-- | :-- | :-- |
| Watches RAM, swap and per-app memory | ✅ | ✅ | ✅ |
| Pushes idle apps to swap / pagefile | ✅ `EmptyWorkingSet` | ✅ `process_madvise` (kernel 5.10+) | ❌ monitor only |
| Knows which app is in front | ✅ | ❌ (uses CPU activity instead) | ❌ |

> macOS does not let one program push another program's memory to swap, so on a
> Mac `autoswap` only shows memory pressure and which idle apps are worth
> closing. macOS compresses and swaps memory by itself.

---

## Quick start: one command

The launcher works out which OS you have, builds `autoswap` with clang (the
first time, or after the code changes), **checks your machine**, and then
starts it:

```bash
# Linux and macOS
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
./run.sh gaming            # or: daily, coding, llm
```

```bat
:: Windows (Command Prompt or PowerShell)
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
run.cmd gaming
```

You only need clang installed; the launcher tells you how if it is missing.
Extra options go straight to `autoswap`, for example
`./run.sh coding --dry-run --protect "Antigravity*"`.

### What the check looks at

The launcher runs `autoswap check` first. You can also run it on its own.
Example output from a Linux laptop with an NVMe drive:

```text
$ ./build/autoswap check
autoswap 0.1.0 system check

System    Ubuntu 24.04.4 LTS | kernel 6.8.0-117-generic | x86_64
Hardware  ThinkPad T14 | AMD Ryzen 7 PRO 5850U | 16 CPUs
RAM       16.0 GB total, 41% used now
Swap      16.0 GB, 0 MB used
          /swapfile -> nvme0n1, NVMe

[ OK ] Trimming    Linux can push idle apps to swap (process_madvise)
[ OK ] Swap        16.0 GB of swap
[ OK ] Swap disk   swap is on NVMe (/swapfile on nvme0n1)
[WARN] Permission  not root: trimming other apps needs sudo or CAP_SYS_NICE
                   fix: run.sh starts autoswap with sudo for you; ...

Result: READY. autoswap will push idle apps to swap on this machine.
```

| Check | What it means |
| :-- | :-- |
| **System** | OS and version, kernel, CPU type (x86_64 / arm64), model, CPU count |
| **Trimming** | Can this OS move another app's memory? Windows: yes. Linux: kernel 5.10+. macOS: no (monitor only) |
| **Swap** | Is there swap or a pagefile, and is it big enough (8–16 GB recommended)? No swap = **FAIL** |
| **Swap disk** | Which disk holds swap: NVMe, SSD, hard disk, or zram (compressed RAM). Works through partitions, LVM and LUKS |
| **Permission** | Linux: root or `CAP_SYS_NICE`. Windows: Administrator (optional; without it, admin apps are skipped) |

The result is one of three:

* **READY**: autoswap will push idle apps to swap. The launcher starts it,
  with `sudo` on Linux when needed.
* **NOT READY YET**: something marked `[FAIL]` (usually no swap) must be
  fixed first; the check prints the exact fix. The launcher stops here.
* **MONITOR ONLY**: macOS, or Linux older than 5.10. autoswap still starts and
  reports memory pressure and the apps worth closing.

`autoswap check` exits with code 0 (ready), 1 (not ready) or 3 (monitor
only), so other scripts can use it too.

---

## How it avoids lag

Pushing the *wrong* app to disk causes the very stutter we want to prevent, so
`autoswap` is careful about what it touches:

* **Only acts under pressure.** Nothing happens until RAM use reaches the *high*
  mark (for example 85%). Then it frees memory until RAM is back at the *low* mark
  (for example 75%) and stops. The gap between the two marks stops it from switching
  on and off over and over.
* **Never touches the app you are using.** It skips the foreground window
  (Windows), any app that used CPU recently, the OS itself (window manager,
  audio, shell), and every app on your protected list.
* **Only idle apps.** An app must be idle for a while (15–60 s depending on the
  profile) before it counts as idle. A newly started app is never trimmed
  straight away.
* **A few apps at a time.** The biggest idle apps go first, at most 2–4 per check.
  An app it just trimmed is left alone for a while.
* **Light itself.** It runs at low CPU and disk priority. It checks every 1–2 s and
  uses about 2 MB of RAM and roughly 0.1% of one CPU core (measured on a Mac
  with about 500 processes running).

A trimmed app is not closed. Its memory goes to swap, and it reloads on its own
when you switch back to it. That takes a moment, which is why only idle apps are
chosen.

```mermaid
graph LR
    A[Check RAM every 1-2 s] -->|RAM >= high mark| B[List apps]
    B --> C{Foreground, protected,<br/>system, busy or small?}
    C -->|yes| D[Leave in RAM]
    C -->|no, idle| E[Biggest idle apps first]
    E --> F[(Swap / pagefile on NVMe)]
    F -->|RAM <= low mark| A
```

## Profiles

Pick the one that matches what you are doing: `--profile gaming`, etc.

| Profile | Starts at | Stops at | Idle needed | Always protected |
| :-- | :-- | :-- | :-- | :-- |
| `daily` (default) | 85% | 75% | 30 s | — |
| `gaming` | 75% | 65% | 15 s | Discord, OBS, TeamSpeak |
| `coding` | 85% | 75% | 60 s | VS Code, Cursor, IntelliJ / PyCharm / CLion, Visual Studio, Xcode, clang/clangd, gcc, ld/lld, make/ninja/cmake, rustc/cargo/rust-analyzer, go/gopls, node, java |
| `llm` | 80% | 70% | 30 s | Ollama, llama.cpp (`llama-server`, `llama-cli`), LM Studio, KoboldCpp, vLLM, Python |

Every setting can be overridden. For example, to protect your game and your
browser:

```bash
autoswap run --profile gaming --protect "eldenring,firefox"
autoswap run --profile coding --protect "Antigravity*"   # trailing * = any name that starts with it
```

---

## Build and run

The [one-command launcher](#quick-start-one-command) does all of this for you.
The steps below are for building and running by hand.

You need **clang** (C++17) and, optionally, **CMake**. There are no other
dependencies. Each OS section has two ways to build: with CMake (also builds
the tests) or with a single `clang++` command.

### Windows 10 / 11

**1. Install the tools** (PowerShell):

```powershell
winget install LLVM.LLVM
winget install Kitware.CMake
winget install Ninja-build.Ninja
winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```

The Visual Studio Build Tools provide the Windows SDK libraries that clang links
against. Close and reopen the terminal afterwards. Then open **"Developer
PowerShell for VS 2022"** from the Start menu.

> Prefer MSYS2? In the **MSYS2 CLANG64** shell run
> `pacman -S --needed git mingw-w64-clang-x86_64-clang mingw-w64-clang-x86_64-cmake mingw-w64-clang-x86_64-ninja`
> and use the same commands below.

**2. Build:**

```powershell
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```powershell
clang++ -std=c++17 -O2 -Iinclude src\main.cpp src\config.cpp src\policy.cpp src\engine.cpp src\sysinfo.cpp src\platform\windows.cpp -lpsapi -luser32 -ladvapi32 -o autoswap.exe
```

**3. Put the pagefile on your NVMe drive.** Press `Win + R`, type `sysdm.cpl`,
then go to **Advanced → Performance Settings → Advanced → Virtual memory →
Change**. Select your NVMe drive and choose **System managed size**. To check it:
`Get-CimInstance Win32_PageFileUsage`.

**4. Run.** Use an **Administrator** terminal so it can also trim apps that run
as Administrator:

```powershell
.\build\autoswap.exe check                       # will it work here? what to fix
.\build\autoswap.exe status                      # RAM, pagefile, biggest apps
.\build\autoswap.exe run --profile gaming --dry-run   # show what it would do
.\build\autoswap.exe run --profile gaming        # start it; Ctrl+C stops
```

**Start automatically at login (optional):**

```powershell
copy .\build\autoswap.exe C:\Tools\autoswap.exe
schtasks /Create /TN "autoswap" /TR "\"C:\Tools\autoswap.exe\" run --profile daily" /SC ONLOGON /RL HIGHEST
```

### Linux

Trimming needs **kernel 5.10 or newer** (check with `uname -r`). Older kernels
run in monitor-only mode.

**1. Install the tools:**

```bash
sudo apt install clang cmake ninja-build git        # Ubuntu / Debian / Mint
sudo dnf install clang cmake ninja-build git        # Fedora
sudo pacman -S clang cmake ninja git                # Arch / Manjaro
```

**2. Build:**

```bash
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```bash
clang++ -std=c++17 -O2 -Iinclude src/main.cpp src/config.cpp src/policy.cpp src/engine.cpp src/sysinfo.cpp src/platform/linux.cpp -o autoswap
```

**3. Make sure you have swap on your NVMe drive.** Without swap, trimmed memory
has nowhere to go. Check with `swapon --show`. If it lists nothing, create a
swap file on a filesystem on the NVMe drive:

```bash
sudo fallocate -l 16G /swapfile      # on btrfs use: sudo btrfs filesystem mkswapfile --size 16g /swapfile
sudo chmod 600 /swapfile
sudo mkswap /swapfile
sudo swapon /swapfile
echo '/swapfile none swap sw 0 0' | sudo tee -a /etc/fstab   # keep it after reboot
```

**4. Run.** Moving another app's memory needs root or the `CAP_SYS_NICE`
capability:

```bash
./build/autoswap check                               # will it work here? what to fix
./build/autoswap status                              # RAM, swap, biggest apps
sudo ./build/autoswap run --profile coding --dry-run # show what it would do
sudo ./build/autoswap run --profile coding           # start it; Ctrl+C stops

# or, instead of sudo every time, give the binary the capabilities once:
sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./build/autoswap
./build/autoswap run --profile coding
```

Linux has no foreground-window API that works on both X11 and Wayland, so the app
you are using is protected because it keeps using CPU. To be sure, add your game
or IDE with `--protect`.

**Start automatically at boot (optional, systemd):**

```bash
sudo cp build/autoswap /usr/local/bin/
sudo tee /etc/systemd/system/autoswap.service >/dev/null <<'EOF'
[Unit]
Description=autoswap: push idle apps to NVMe swap before RAM runs out

[Service]
ExecStart=/usr/local/bin/autoswap run --profile daily
Restart=on-failure

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl enable --now autoswap
journalctl -u autoswap -f      # watch what it does
```

### macOS (monitor only)

**1. Install the tools:**

```bash
xcode-select --install          # Apple clang
brew install cmake ninja        # optional, only for the CMake build
```

**2. Build:**

```bash
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```bash
clang++ -std=c++17 -O2 -Iinclude src/main.cpp src/config.cpp src/policy.cpp src/engine.cpp src/sysinfo.cpp src/platform/macos.cpp -o autoswap
```

**3. Run:**

```bash
./build/autoswap check           # what this Mac is; confirms monitor-only mode
./build/autoswap status          # RAM, swap and the biggest apps you could close
sudo ./build/autoswap status     # also include apps of other users and the system
./build/autoswap run -v          # report memory pressure over time
```

macOS keeps swap on the internal SSD (NVMe on every recent Mac) and manages it
by itself, so there is nothing to set up.

---

## Commands and options

```text
autoswap check  [options]     check this machine: will autoswap work here?
autoswap status [options]     show RAM, swap and what could be trimmed
autoswap run    [options]     keep watching RAM and trim when needed (Ctrl+C stops)
autoswap trim <pid>           push one process to swap now
autoswap help | version

--profile NAME        daily (default), gaming, coding, llm
--high PCT            start trimming when RAM use reaches PCT
--low PCT             stop trimming when RAM use drops to PCT
--interval SEC        seconds between checks
--idle SEC            an app must be idle this long before it is trimmed
--cooldown SEC        wait this long before trimming the same app again
--max-per-cycle N     trim at most N apps per check
--min-rss MB          ignore apps using less than MB of RAM (default 50)
--protect a,b,c       never trim these apps (adds to the profile's list; "name*" matches a prefix)
--dry-run             only print what would be trimmed
-v, --verbose         print RAM use on every check
```

What `run` prints when it trims (example):

```text
[21:04:11] RAM at 88%: freeing about 2.0 GB from idle apps
[21:04:11] trimmed chrome.exe (pid 9120): 1.3 GB moved out of RAM
[21:04:11] trimmed Teams.exe (pid 4412): 610 MB moved out of RAM
[21:04:15] RAM back to 74%: idle
```

## Good to know

* **It is not extra RAM.** Swap on NVMe is far slower than RAM. `autoswap`
  decides *what* goes to swap (idle apps, not the one you use), so the slowdown
  lands where you won't notice it.
* **Switching back to a trimmed app** takes a moment while its memory loads
  back from the SSD.
* **SSD writes:** trimming writes to the SSD only when RAM is actually tight,
  and only for idle apps; the rest of the time `autoswap` writes nothing.
* **Swap is required** on Windows and Linux. With no swap or pagefile,
  `autoswap status` and `run` print a warning.

## Project layout

```text
include/autoswap/   headers: types, config, policy, engine, platform interface
src/policy.cpp      which apps to trim (pure logic, fully unit-tested)
src/engine.cpp      one check: read memory -> learn idle times -> trim
src/config.cpp      command line and profiles
src/sysinfo.cpp     `check`: rules that decide READY / NOT READY / MONITOR ONLY
src/main.cpp        check / status / run / trim commands
src/platform/       windows.cpp, linux.cpp, macos.cpp (each builds only on its OS)
tests/              unit tests + a smoke test against the real OS
run.sh              one-command launcher for Linux and macOS
run.cmd, run.ps1    one-command launcher for Windows
```

## License

MIT License

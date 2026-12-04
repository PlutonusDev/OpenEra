<div align="center">

<img src="docs/images/banner.gif" alt="OpenEra: Xbox-on-Windows Compatibility Layer" width="720">

**An open-source compatibility layer for running Xbox Series X|S titles natively on Windows.**

[![Download the latest release](https://img.shields.io/badge/Download-Latest%20release-2EA44F?style=for-the-badge&logo=github&logoColor=white)](https://github.com/PlutonusDev/OpenEra/releases/latest)

[![Latest version](https://img.shields.io/github/v/release/PlutonusDev/OpenEra?include_prereleases&sort=semver&style=for-the-badge&label=Version)](https://github.com/PlutonusDev/OpenEra/releases)
[![Discord](https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white)](https://discord.gg/openera)
[![License: GPL v3](https://img.shields.io/badge/License-GPLv3-blue?style=for-the-badge)](LICENSE)
![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078D4?style=for-the-badge&logo=windows&logoColor=white)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=for-the-badge&logo=cplusplus&logoColor=white)

[**Join our Discord**](https://discord.gg/openera) · [API Coverage](#api-coverage) · [Architecture](#architecture) · [Project Status](#project-status) · [Compatibility](COMPATIBILITY.md) · [Building](#building-from-source) · [Contributing](CONTRIBUTING.md)

</div>

---

OpenEra is an experimental translation layer and runtime environment for Xbox titles. Its first target is **GameCore**: Xbox Series X|S titles built with the GDK. **Era** (Xbox One) titles are a later goal.

Modern Xbox consoles run a customized Windows NT kernel and Direct3D 12 runtime under a hypervisor, on the same x86-64 architecture as a desktop PC. So OpenEra doesn't emulate the CPU. The title's code runs natively. OpenEra loads it with its own PE loader, reimplements the console system modules it calls, recompiles its GPU shaders for desktop Direct3D 12, and passes plain Win32 and C runtime calls through to Windows.

OpenEra runs an **unpacked title folder** you own (the folder containing `MicrosoftGame.config`). It never decrypts or unpacks game packages.

> [!IMPORTANT]
> OpenEra is an educational and interoperability research project developed under a strict clean-room policy. It contains no Microsoft binaries, encryption keys, SDK headers or game assets. You supply your own unpacked titles.

## 💬 Community

Development discussion, progress updates and help all happen on Discord.

<div align="center">

### [👉 Join the OpenEra Discord 👈](https://discord.gg/openera)

</div>

## API Coverage

<a href="COMPATIBILITY.md"><img src="docs/compatibility/api-coverage.svg" alt="OpenEra API coverage" width="100%"></a>

Each square is a public API function a title can call. See [COMPATIBILITY.md](COMPATIBILITY.md) for the full API matrix and feature status.

<a href="COMPATIBILITY.md#console-only-gdkx-apis"><img src="docs/compatibility/gdkx-coverage.svg" alt="OpenEra console-only API coverage" width="100%"></a>

Console-only (GDKX) APIs, gathered from compatibility reports and implemented clean-room.

## Architecture

OpenEra bridges the differences between the GameCore environment and standard Windows APIs:

| Subsystem | Responsibility |
| :--- | :--- |
| **Loader** | Loads the title's executable and its own DLLs with OpenEra's PE loader, and binds imports to title modules, OpenEra shims or the host's Windows DLLs. Anything unimplemented becomes a recorded stub. |
| **Kernel & System Modules** | Reimplements the console system modules titles import, mapping compatible functions onto desktop Windows and shimming the rest: memory, threading, files and the Gaming Runtime. |
| **Graphics (D3D12.x → D3D12)** | Maps Xbox Direct3D 12 extensions onto desktop Direct3D 12, recompiles RDNA2 shader code to DXIL and detiles console texture layouts. |
| **Storage** | Redirects title paths to the title folder through a copy-on-write layer, so the original files are never modified, and handles DirectStorage requests. |
| **Audio** | Redirects XMA2 hardware audio decoding to a host decoder. |
| **Input & System Services** | Maps Xbox Gaming Runtime Services and controller protocols to Windows `Gaming.Input` / XInput. |

## Project Status

OpenEra is in **early development**. No commercial titles run yet.

| Component | Area | Status | Notes |
| :--- | :--- | :---: | :--- |
| Build system & CI tooling | `CMake` | ✅ Done | C++20, `/W4 /WX`, MSVC + Clang-CL, C++ Core Check, clang-format / clang-tidy, Catch2 tests. |
| Binary stream reader | `Core` | ✅ Done | Bounds-checked, non-throwing `ByteReader` used by every parser. |
| Logging | `Core` | ✅ Done | Thread-safe, levelled logger with sinks for the console, a file, an attached debugger and a log window. |
| Configuration and assertions | `Core` | ✅ Done | Typed settings from TOML files and the command line (`openera config` lists them); `OPENERA_ASSERT` / `OPENERA_VERIFY` for Debug builds. |
| PE/COFF reader | `Loader` | ✅ Done | PE32+ headers, sections, imports, exports, relocations, TLS, exception and delay-import directories. |
| PE/DLL loader & import resolver | `Loader` | 🟡 In progress | Loads the title and its own DLLs, links them to each other, to shims and to host Windows DLLs, registers their unwind data so exceptions work, and starts them (static TLS, TLS callbacks, DllMain and the entry point). |
| Run an unpacked title folder | `App` | ✅ Done | `openera run` reads `MicrosoftGame.config` and starts the title. |
| Console system modules | `Kernel` | 🟡 In progress | Shim framework and unimplemented-call registry in place; module mapping and API shims next. |
| Direct3D 12.x translation | `Graphics` | 🟡 In progress | Desktop DXGI / Direct3D 12 run natively on the NVIDIA or AMD GPU (`--gpu` to choose). D3D12.x COM wrappers, command list translation and presentation next. |
| Shader recompiler | `Graphics` | 🟡 In progress | RDNA2 shader code to DXIL, through HLSL and the DirectX Shader Compiler. Shaders don't read memory or textures yet. |
| Storage | `Kernel` | 🟡 In progress | Copy-on-write layer over the title folder: the title's writes go to a per-title overlay, so its folder is never modified. Console path redirection and DirectStorage next. |
| Controller input | `Input` | ⚪ Planned | GameInput gamepad mapping. |
| Audio subsystem | `Audio` | ⚪ Planned | XMA2 decoding and audio endpoint mapping. |
| XVD / XVC container parser | `Loader` | ✅ Done | Header validation, section layout and XVC region table. Unencrypted only; not needed for M1. |
| First Series X\|S title booting to menu | Milestone | ⚪ Planned | [M1](https://github.com/PlutonusDev/OpenEra/milestone/1): the first end-to-end compatibility milestone. |
| Xbox One (Era) titles | Later | ⚪ Planned | After Series X\|S titles work. |

**Legend:** ✅ Done · 🟡 In progress / in review · ⚪ Planned

## Building from Source

### Prerequisites

| Requirement | Version |
| :--- | :--- |
| **OS** | Windows 10 (22H2+) or Windows 11, x64 |
| **Compiler** | Visual Studio 2022+ (MSVC v143+) or Clang-CL |
| **Build tools** | CMake 3.25+ and Ninja |
| **SDK** | Windows 11 SDK (10.0.22621.0 or newer) |

### Build and test

Run these from a **Visual Studio Developer PowerShell (x64)**:

```powershell
git clone https://github.com/PlutonusDev/OpenEra.git
cd OpenEra

cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

To build with Clang-CL instead, add `-DCMAKE_CXX_COMPILER=clang-cl` to the first `cmake` command.

### Running a title

`openera` runs an unpacked title folder, the folder that contains `MicrosoftGame.config`:

```powershell
build\src\App\openera.exe info <title folder>
build\src\App\openera.exe run <title folder>
```

While it runs, the title sees itself as the process: `GetModuleFileName`, `GetCommandLine` and `QueryFullProcessImageName` report its executable, and the current directory is the title folder. Anything after `--` is passed on as the title's own arguments: `openera run <folder> -- -windowed`.

`run` starts the Xbox Series X|S executable by default; `--exe <Id>` picks another one from the config, and `--no-start` only loads and links it. `--gpu` picks the GPU: by default OpenEra puts the NVIDIA or AMD GPU in front of the title (on hybrid laptops too), and `--gpu nvidia|amd|intel|<index>` overrides that. Logging is set with `--log-level` (`trace`, `info`, `warn` or `error`) and `--log-file <path>`, and `--log-window` shows the log in its own window, coloured by level, that stays open after the title ends. While a console title starts, an animated OpenEra splash covers its window until its first frame; `--set ui.splash=false` turns it off. Shift+F1 toggles a performance overlay; `--set ui.performance_overlay=true` shows it at start. Run `openera --help` for the full list.

#### Reports

Every `run` keeps a report in `%LOCALAPPDATA%\OpenEra\Titles\<identity>\Reports\<time>\`. OpenEra prints the folder at the start and end of the run.

- **`openera.log`:** the whole log.
- **`summary.txt`:** the title, OpenEra's version and the unimplemented calls the title made.

Both are written as the title runs, so they survive a crash, a hang you end yourself, or closing OpenEra early. The summary's status line says how the run ended. If the title crashed, it gives the exception and where it happened, such as `crashed: 0xC0000005 (access violation reading 0x0) at game.exe+0x1a2b`. If it still says `running`, OpenEra itself was killed or crashed.

The log names each start-up step as it begins: TLS callbacks, `DllMain` calls and the entry point. While a title runs it adds a "still running" line at 10, 30 and 60 seconds, then every 5 minutes. So a log that stops shows where. The newest 10 reports per title are kept. Attach both files to a [compatibility report](https://github.com/PlutonusDev/OpenEra/issues/new?template=compatibility_report.yml).

#### Shaders

Series X|S titles ship their shaders as native console GPU code, which no desktop driver takes. OpenEra never hands that code to the driver, on any GPU. It uses DXIL translated from it and kept per title in `%LOCALAPPDATA%\OpenEra\Titles\<identity>\Shaders`, keyed by each shader's SHA-256. Until a shader is translated, the work that uses it is skipped. Console GPU code is recompiled to HLSL and compiled with the DirectX Shader Compiler (`dxcompiler.dll` and `dxil.dll`, shipped beside `openera.exe`). Recompiled shaders read and write the title's memory by GPU address, and get their root constants and root descriptors in the registers native code expects them in. They don't yet sample textures ([#219](https://github.com/PlutonusDev/OpenEra/issues/219)). Of the typed buffer accesses, only `tbuffer_load_format_*` loads in formats of 8-, 16- or 32-bit components are read ([#229](https://github.com/PlutonusDev/OpenEra/issues/229)), and descriptor tables don't yet hold console descriptors ([#228](https://github.com/PlutonusDev/OpenEra/issues/228)), so reads through them give zeros. Instructions without a translation do nothing, are listed in the run's stub summary, and a pixel shader that has any draws magenta. Compute pipelines a title makes from bare native code, with no shader container, are recompiled the same way, but their user SGPRs aren't filled yet ([#239](https://github.com/PlutonusDev/OpenEra/issues/239)); graphics pipelines made that way are recompiled too, and their desktop pipelines are made when the title draws, for the targets it draws to. Those draw with the desktop's default blend, depth and cull state until their register state is read ([#242](https://github.com/PlutonusDev/OpenEra/issues/242)).

- **`--shaders runtime`** (the default): uses what's translated, and translates the rest as the title creates its pipelines, keeping the results for next time.
- **`--shaders cache`:** uses only what's already translated, so nothing is translated while the title runs.
- **`--shaders off`:** translates and uses nothing.

`openera bake <title folder>` translates ahead of time, on one thread per processor (`--jobs <n>` to choose): the largest shaders first, as many at once as free memory allows, and the smallest beside them while a large one waits for memory. It works through the shaders earlier runs of the title met. `--scan` also looks through the title's files for shaders stored uncompressed; shaders in compressed archives are only met by running the title.

#### Settings

Every option is also a setting, so you don't have to repeat it. Settings come from, in order (later ones win):

1. `%LOCALAPPDATA%\OpenEra\openera.toml` (or the file given with `--config <path>`);
2. the title's own `%LOCALAPPDATA%\OpenEra\Titles\<identity>\openera.toml`;
3. the command line: the options above, and `--set <key>=<value>` for any setting.

```toml
# %LOCALAPPDATA%\OpenEra\openera.toml
[log]
level = "info"
file = 'C:\Logs\openera.log'
file_mode = "truncate"   # or "append"

[graphics]
gpu = "nvidia"
shaders = "cache"        # or "runtime" (the default) or "off"
```

`openera config [<title folder>]` lists every setting with its description, current value and where that value came from. A bad value is reported with its file and line, and the previous value is kept. The files use a subset of TOML: tables, `key = value`, strings, integers, floats, booleans and comments.

The title's own debug output (`OutputDebugString`) appears in the log as `Title: ...` lines, and the timer resolution is raised to 1 ms while it runs.

OpenEra never modifies the title folder: anything the title writes, creates or deletes there (through Win32, the C runtime or the C++ standard library) goes to a per-title overlay under `%LOCALAPPDATA%\OpenEra\Titles\<identity>\Overlay`, and the title sees the two merged. Delete that folder to reset the title.

After the title runs, `openera` exits with the title's own exit code, including when the title ends the process itself (`ExitProcess`, or `exit` after `main` returns): OpenEra catches that, logs its summary and then exits with that code. Otherwise it exits with:

| Code | Meaning |
| :---: | :--- |
| 0 | Success |
| 1 | Unexpected error |
| 2 | Bad command line |
| 3 | Not a folder, or a game package (OpenEra never decrypts or unpacks packages) |
| 4 | `MicrosoftGame.config` missing or unusable, or no such executable |
| 5 | Loading or linking the title failed |
| 6 | Starting the title failed |

## Contributing

Contributions are welcome. Before starting on something large, say hello on [Discord](https://discord.gg/openera) so work isn't duplicated.

All contributions must follow the clean-room policy. Only use public documentation, observable runtime behaviour, or compatibly licensed open-source projects (with attribution). Never submit leaked code, disassembled Microsoft code, SDK headers or keys.

Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a pull request. It covers the clean-room rules in detail, toolchain setup, the build and lint checks CI runs, code style, commit messages and compatibility reports.

## License

OpenEra is licensed under the [GNU General Public License v3.0](LICENSE).

<sub>Xbox, Xbox One, Xbox Series X|S and Direct3D are trademarks of Microsoft Corporation. OpenEra is not affiliated with or endorsed by Microsoft.</sub>

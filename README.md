# C++ GB Emu by Qwen

[![Windows x64 build](https://github.com/siddop422/cpp-gb-emu-by-qwen/actions/workflows/windows-release.yml/badge.svg)](https://github.com/siddop422/cpp-gb-emu-by-qwen/actions/workflows/windows-release.yml)

A small, single-file **Game Boy Advance (GBA)** emulator written in C++17 for Windows.

> **Platform clarification:** despite the repository name, the supplied program emulates the **Game Boy Advance**, not the original monochrome Game Boy or Game Boy Color. Its source file and window title identify it as a GBA emulator.

## Download

See the [Releases](https://github.com/siddop422/cpp-gb-emu-by-qwen/releases) page for the Windows x64 executable and ZIP package. Releases are built automatically by GitHub Actions when code is pushed to `main`.

The executable is built with the MSVC runtime statically linked (`/MT`) and uses Windows system libraries.

## Run

1. Download `gba-emu-windows-x64.zip` from Releases and extract it.
2. Start `gba.exe`.
3. Drop a legally dumped `.gba` ROM onto the window, or press **F1** to browse for one.
4. The emulator optionally reads `bios.bin` (16 KiB) from its working directory. Without it, the source uses its HLE BIOS path.

The emulator does **not** include BIOS files or game ROMs. Supply your own legally obtained files.

## Controls

| Key | GBA control / action |
|---|---|
| Arrow keys | D-pad |
| Z | B |
| X | A |
| A | L |
| S | R |
| Enter | Start |
| Backspace | Select |
| F1 | Open ROM |
| F2 | Reset |
| F5 | Pause / resume |
| F6 | Toggle fast-forward |
| F7 | Toggle mute |
| Esc | Quit |

You can also drag and drop a `.gba` file onto the emulator window.

## Saves

Battery-backed SRAM, Flash and EEPROM save data is stored beside the ROM as a `.sav` file. Saves are flushed periodically and when the emulator exits or switches ROMs. Save states are not implemented.

## Build from source

Requirements: Windows 10/11 and Visual Studio 2022 C++ build tools (MSVC).

Open **x64 Native Tools Command Prompt for VS 2022** in this folder and run:

```bat
build.bat
```

Or build manually:

```bat
cl /nologo /O2 /MT /EHsc /std:c++17 /Fe:gba.exe gba.cpp /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib winmm.lib comdlg32.lib shell32.lib
```

No third-party emulator library is required.

## Implemented scope and limitations

The supplied implementation includes an ARM7TDMI ARM/THUMB interpreter, HLE BIOS path, display modes 0–5, sprites, windows, blending, mosaic, DMA, timers, IRQs, PSG/FIFO audio, SRAM/Flash/EEPROM saves and basic RTC support.

It is **not cycle-accurate**. Some games or hardware edge cases may not work correctly. The code does not currently provide save states. The feature list describes the implementation in the supplied source; it is not a claim of full commercial-game compatibility.

## Project files

- `gba.cpp` — emulator and Win32 frontend
- `build.bat` — local MSVC build helper
- `.github/workflows/windows-release.yml` — Windows x64 build and release automation

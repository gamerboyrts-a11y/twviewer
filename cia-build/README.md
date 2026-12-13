# Building TwViewer 1.0.8

Use the stock devkitPro toolchain under `C:\devkitPro` with devkitARM, libctru,
citro2d, citro3d and the 3DS portlibs. The project includes its FFmpeg libraries.
Place Windows builds of [makerom](https://github.com/3DSGuy/Project_CTR/releases)
and [bannertool](https://github.com/diasurgical/bannertool/releases) in
`cia-build/tools/` or on PATH.

## Build on Windows

From the project root, run the following command in PowerShell.

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\cia-build\build_cia.ps1
```

The script builds both packages from the same executable. The CIA uses title ID `000400000ECA1100` and version 1032. Installing it updates TwViewer on the HOME Menu.

| Local output | Release file | How to use it |
| --- | --- | --- |
| `twviewer-1.0.8.cia` | `twviewer.cia` | Install with FBI. |
| `twviewer-1.0.8.3dsx` | `twviewer.3dsx` | Copy to `sd:/3ds/` for Homebrew Launcher. |

## Hardware video decoding

The installed CIA keeps the MVD hardware decoder open across channel and quality changes. TwViewer waits for workers to stop before releasing their buffers. Each stream starts with fresh headers and a keyframe. Compatibility mode uses separate software buffers.

After video initialization, TwViewer checks the loader and title ID. For a matching installed title, the linker wrapper keeps the heaps and decoder buffers mapped until the APT close callback. The operating system then reclaims them when the process exits. Homebrew Launcher and unrecognized titles follow the standard shutdown path.

Review the wrapper against [libctru's final exit routine](https://github.com/devkitPro/libctru/blob/master/libctru/source/system/ctru_exit.c) when updating the SDK.

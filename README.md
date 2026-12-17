# TrayMon

CPU, RAM and GPU usage as plain numbers in the Windows system tray.
One small C file, pure Win32, no runtime, no installer.

![TrayMon in the Windows 11 taskbar](docs/tray.png)

| Icon | Shows |
|---|---|
| Blue | CPU % |
| Purple | RAM % |
| Green | GPU % (the busiest engine of the busiest GPU) |

Icons turn red at 90% or more:

| Normal | 90% and up |
|---|---|
| ![Blue, purple and green icons](docs/normal.png) | ![Three red icons](docs/high.png) |

The first picture is a real taskbar; these two are drawn by the app's own icon code with sample values. All are enlarged.

Hover over any icon for details:

```
CPU 3%
RAM 34%  (32.4 / 95.2 GB)
Intel(R) Graphics 0%
NVIDIA GeForce RTX 5060 Ti 10%
```

Right-click for **Start with Windows** and **Exit**.

## Footprint

Measured on Windows 11 with an NVIDIA and an Intel GPU:

| | |
|---|---|
| Program file | 9 KB |
| Private memory | about 1.5 MB |
| CPU per refresh (every 5 seconds) | about 3 ms |

## Build

You need the Visual Studio 2022 Build Tools with the C++ workload and a Windows SDK. Then run:

```
build.cmd
```

This creates `traymon.exe`. Put it where you want to keep it, then start it. "Start with Windows" remembers that location.

Windows 11 may hide new icons behind the `^` arrow. Drag them onto the taskbar, or turn them on under
**Settings > Personalization > Taskbar > Other system tray icons**.

To change how often it refreshes, edit `REFRESH_MS` in `traymon.c` and rebuild.

## How it works

- **CPU:** `GetSystemTimes`
- **RAM:** `GlobalMemoryStatusEx`
- **GPU:** `D3DKMTQueryStatistics`, the Windows graphics kernel's own counters, so it is not tied to one GPU vendor.

Good to know:

- The icons stop at 99. The tooltip shows 100%.
- GPU shows 0% for the first 5 seconds, because it needs two readings to compare.
- GPU engines that have not been used since boot are checked in turn, to save time. The first use of one,
  such as the video encoder, can take up to about 45 seconds to show.

## License

[MIT](LICENSE)

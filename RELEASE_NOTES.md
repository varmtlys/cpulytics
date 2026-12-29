v0.8

Features

cpulytics runs on Linux and macOS. The decisions, the settings and the seven languages are the same code as on Windows, the tray, the settings window and the notifications are native to each system. Both versions are new: their test suites run on every build, but their windows have seen little real use yet.

On Linux a demotion is nice 10, then nice 19, for every thread of the process. Raising a priority back needs `CAP_SYS_NICE` (`sudo setcap cap_sys_nice+ep <binary>`); without it cpulytics only watches and the tray menu shows the command. It needs GTK 3 and the Ayatana AppIndicator library. The foreground protection and the fullscreen immunity see X11 and Xwayland windows, not native Wayland ones.

On macOS a demotion is the background policy of the system, one step, which also moves the work to the efficiency cores of Apple silicon. The disk image is universal and needs macOS 11 or newer. The app is not notarised: allow the first start in System Settings, Privacy & Security.

The icon is a green leaf now.

Fixes

"Restore all now" is no longer undone by the next sample. A process that was still busy was demoted again within seconds, now the usual `action_cooldown_seconds` pause applies first.

The list of processes held by a run that was killed is dropped only after the process table was read. A failed read at startup lost the list and left those processes at a lowered priority.

Docs

The readme describes installing, building and the differences on Linux and macOS.

Full Changelog: v0.7.1...v0.8

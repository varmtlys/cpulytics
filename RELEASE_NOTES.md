v0.9

Features

The whole program you are working in is protected, not only the process that owns the window. A browser does its work in child processes, and those were demoted while you were using it. Now parents and children running the same executable count as one program: none of them is demoted while it is in front, and all of them are restored at once when you switch to it. Other programs it started, such as a build in a terminal, are still managed.

Nothing is demoted while the cpu has room for everyone. A priority only matters when processes compete for the cpu, so a demotion now also needs the whole machine to be at least `min_load_percent` busy over the last ten seconds. The averages are kept meanwhile, so once the machine gets busy the offender is demoted within seconds.

Improvements

The notifications name the priority levels in the language of the interface.

`config.ini` and `state.txt` are replaced in one step, so a crash or a full disk in the middle of a save leaves the previous file instead of half of a new one.

The build script refuses to run only when the running copy is the very exe it is about to replace, not for a cpulytics started from any other folder.

Upgrade notes

`min_load_percent` is new and defaults to 50, so cpulytics demotes less often than before. An existing `config.ini` works as it is; set `min_load_percent = 0` to demote regardless of the load, as v0.8 did.

Full Changelog: v0.8...v0.9

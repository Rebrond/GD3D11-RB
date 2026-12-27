# Union plugins

Union plugins (x86 DLLs loaded by Union from `system\Autorun`) for Gothic II NotR 2.6 fix, tested with The Chronicles
of Myrtana. What each one does: [`PLUGINS_EN.txt`](PLUGINS_EN.txt) / [`PLUGINS_PL.txt`](PLUGINS_PL.txt) (Polish).

- `0UnionStackReserveFix`, `UnionCrashInfo`, `UnionHighFpsFix`: installed with the release (`system\Autorun`).
- All others: optional (`Optional Plugins` folder of the release zip).

Every plugin checks the exact Gothic2.exe (2.6 fix) and the bytes it patches and stays inactive if they differ.
No plugin writes a log file unless `Log=1` is set in its `.ini` (UnionCrashInfo writes crash reports only with `CrashReports=1`).

Build: `build_all.bat` (Visual Studio 2022+ C++ x86 tools; `VCVARS` = path of `vcvarsall.bat` if not default;
`GOTHIC_API` = checkout of https://gitlab.com/union-framework/gothic-api for UnionCrashInfo). Output: `build\`.
Some plugins have a `selftest.bat` (logic tests; UnionWaynetFix/UnionWayBoxFix read a Gothic2.exe given as argument).

License: GNU GPL v3 (see `../LICENSE`).

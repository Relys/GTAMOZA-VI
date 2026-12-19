# Third-party code built into MozaVI

Both are kept here as source so MozaVI builds from this repository alone, offline.

| Folder | What | Upstream | License |
|---|---|---|---|
| `minhook/` | MinHook 1.3.3 (function hooking): `include/`, `src/` | https://github.com/TsudaKageyu/minhook (tag v1.3.3) | BSD 2-clause, `minhook/LICENSE.txt` |
| `vicehook-sdk/` | ViceHook's plugin SDK headers (`main.h`, `natives.h`, `nativecaller.h`, `types.h`) | https://github.com/0x000NULL/vicehook, `sdk/inc` at commit a204bbbc2bf056a11dd3f5813e0d8736288297d9 | MIT, `vicehook-sdk/LICENSE` |

`vicehook-sdk/ViceHook.def` lists the functions ViceHook.dll exports (the `VH_API` lines of `main.h`). CMake makes
the import library `ViceHook.lib` from it with MSVC's `lib.exe`, so ViceHook itself does not have to be built to
build MozaVI. At run time MozaVI uses the `ViceHook.dll` the user installs beside it.

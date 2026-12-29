# Rotating cube on Windows x64

[![A frame from the statically linked executable](../../docs/assets/raylib.png)](cube.ir)

Build the LCB driver first. This example also needs MSVC x64 build tools, a Windows SDK and a working graphics driver.

```powershell
.\build.ps1 -Msvc
.\examples\raylib\build.ps1
.\examples\raylib\build\cube-static.exe
.\examples\raylib\build\cube-dynamic.exe
```

[The build script](build.ps1) downloads the [raylib 6.2 MSVC archive](https://github.com/raysan5/raylib/releases/download/6.2/raylib-6.2_win64_msvc16.zip) on first use and verifies its SHA-256 digest. It caches the package under `examples/raylib/build/vendor/`. See the [raylib license](RAYLIB-LICENSE.txt).

LCB compiles [the scene](cube.ir) once and uses its PE linker for both executables. MSVC's `editbin` sets the Windows GUI subsystem after linking. To build each variant from a single IR file, [export the complete sources](../README.md#single-file-examples) and run `.\examples\raylib\build.ps1 -SourceDirectory build/sources`.

| Program | raylib input | What to keep |
| --- | --- | --- |
| [Static](static.ir) | `raylib.lib` | `cube-static.exe` |
| [Dynamic](dynamic.ir) | `raylibdll.lib` | `cube-dynamic.exe` and the matching `raylib.dll` |

“Static” describes how raylib is linked. Both programs use Windows system libraries and the Microsoft runtime.

Press **Space** to pause or resume, **R** to reset the rotation and **Esc** to close the window. Passing two file names saves frames 0 and 48 before exiting.

```powershell
Set-Location examples/raylib/build
.\cube-static.exe first.png later.png
```

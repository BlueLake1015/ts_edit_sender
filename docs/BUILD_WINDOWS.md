# Building on Windows by hand

From an empty computer to the running program. Nothing here needs Linux or ssh.

## 1. Install the tools

| | What | Notes |
|---|---|---|
| Visual Studio | 2022 or 2026, any edition, with the workload **Desktop development with C++** | Brings the compiler, the Windows SDK, CMake and Ninja |
| Qt | 6.8.3 for **MSVC 2022 64-bit** | The same Qt is right for Visual Studio 2026. A Visual Studio extension for Qt is not needed. |
| FFmpeg | A *shared* build, 6.1 or later | Optional: only for the pictures in the editor |

**Qt**: either with the online installer from qt.io (custom installation, Qt 6.8.3, *MSVC 2022
64-bit*, folder `C:\Qt`), or without an account, if Python is installed:

```bat
pip install aqtinstall
python -m aqt install-qt windows desktop 6.8.3 win64_msvc2022_64 -O C:\Qt
```

The projects look for it in `C:\Qt\6.8.3\msvc2022_64`.

**FFmpeg**: for example `ffmpeg-n9.1-latest-win64-lgpl-shared-9.1.zip` from
<https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases>. It has to be a `shared` one. Builds with
`gpl` in the name put the whole program under the GPL when you pass it on.

## 2. Get the sources

```bat
git clone https://github.com/BlueLake1015/ts_edit_sender.git C:\src\ts_edit_sender
```

or **Code > Download ZIP** on GitHub. Choose a short folder without special rights, not
`C:\Program Files`.

Unpack FFmpeg into `deps\ffmpeg` there, so that these exist:

```
C:\src\ts_edit_sender\deps\ffmpeg\bin\avcodec-63.dll
C:\src\ts_edit_sender\deps\ffmpeg\include\libavcodec\avcodec.h
C:\src\ts_edit_sender\deps\ffmpeg\lib\avcodec.lib
```

### Qt or FFmpeg somewhere else

Create `vs\local.props`. It stays on your computer, git ignores it:

```xml
<Project xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <PropertyGroup>
    <TseQtDir>D:\Qt\6.8.3\msvc2022_64</TseQtDir>
    <TseFFmpegDir>D:\ffmpeg</TseFFmpegDir>
  </PropertyGroup>
</Project>
```

Environment variables with the same names do the same. Visual Studio has to be started again after
a change of either.

## 3. Build in Visual Studio

1. Open `TsEditSender_vs2022.sln` in Visual Studio 2022, or `TsEditSender_vs2026.sln` in 2026. The
   projects take the compiler of the Visual Studio that opens them; do not retarget them.
2. Choose **Release** and **x64** in the toolbar.
3. **Build > Build Solution** (Ctrl+Shift+B).
4. **Debug > Start Without Debugging** (Ctrl+F5) starts the program. To look for errors, choose
   **Debug** instead of Release and press F5.

| Project | Result |
|---|---|
| `TsEditSender` | the program |
| `TsEditSenderUi`, `tscore` | its windows and the transport stream functions, as libraries |
| `tstool` | the command line tool |
| `tscore_tests`, `ui_tests` | the tests |

Everything goes to `out\vs2022\Release`, `out\vs2022\Debug`, `out\vs2026\Release` or
`out\vs2026\Debug`, together with the DLLs of Qt and FFmpeg. Both versions of Visual Studio can be
used side by side with the same sources.

## 4. Or build on the command line

`scripts\build.bat` finds Visual Studio, builds and runs the tests. It works in any command prompt:

```bat
cd /d C:\src\ts_edit_sender
scripts\build.bat 2022
scripts\build.bat 2026
scripts\build.bat 2026 solution Debug
```

The same by hand, in the **x64 Native Tools Command Prompt** of the Visual Studio version:

```bat
cd /d C:\src\ts_edit_sender
msbuild TsEditSender_vs2022.sln -m -p:Configuration=Release -p:Platform=x64
```

With CMake instead of the solution, in the same prompt. FFmpeg has to be named here, and the DLLs
are not copied but found over `PATH`:

```bat
set FFMPEG_ROOT=C:\src\ts_edit_sender\deps\ffmpeg
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:\Qt\6.8.3\msvc2022_64
cmake --build build
set PATH=C:\Qt\6.8.3\msvc2022_64\bin;%FFMPEG_ROOT%\bin;%PATH%
build\bin\TsEditSender.exe
```

## 5. Run the tests

`build.bat` has already done it. After a build in Visual Studio:

```bat
powershell -ExecutionPolicy Bypass -File scripts\run_tests.ps1 -Folder out\vs2022\Release
```

The last line has to be `16 of 16 test groups passed`. The tests take about 10 seconds and send only to
this computer.

## 6. Use it on another computer

Copy the folder `out\vs2022\Release` or `out\vs2026\Release`. `*.lib`, `*.pdb`, `tscore_tests.exe`
and `ui_tests.exe` can be left out. The other computer needs the current
[Visual C++ Redistributable for x64](https://aka.ms/vc14/vc_redist.x64.exe). A Debug
build runs only where Visual Studio is installed.

## When something goes wrong

| Message | Reason and remedy |
|---|---|
| `Qt 6 for MSVC is not in ...` | Qt is missing or in another folder: see `vs\local.props` above |
| `FFmpeg is not in ...: the editor will show no pictures.` | Only a hint. After adding FFmpeg use **Build > Rebuild Solution**. |
| `Visual Studio 2022 was not found` (or 2026) | `build.bat` looks in `C:\Program Files\Microsoft Visual Studio`; the C++ workload has to be installed |
| `MSB8020`, build tools cannot be found | The workload **Desktop development with C++** is missing |
| `LNK1104: cannot open file '...TsEditSender.exe'` | The program is still running: close it |
| `LNK1235: corrupt or invalid COFF symbol table`, or other linker errors after an update of the sources | **Build > Rebuild Solution**. If that does not help, close Visual Studio and delete `out`; it has only results of the build. |
| `Qt6Core.dll` or `avcodec-63.dll` was not found | Start the program from its `out` folder. After a build with CMake, set `PATH` as above. |
| `VCRUNTIME140.dll` or `MSVCP140.dll` was not found | Install the Redistributable |

### Edit and Continue

Debug builds link completely each time instead of incrementally, so a link never depends on the
remains of an earlier one. *Edit and Continue* does not work then. If you want it, add this to the
`PropertyGroup` in `vs\local.props` and rebuild:

```xml
<TseIncrementalLink>true</TseIncrementalLink>
```

### After adding or removing a source file

Add it to the `CMakeLists.txt` of its folder and run `python scripts\make_vs_projects.py`, which
writes the solutions and the files in `vs` anew. Files added in Visual Studio itself are lost
then.

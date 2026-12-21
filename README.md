# Classic Notepad

<img width="931" height="300" alt="image" src="https://github.com/user-attachments/assets/2fa66227-88b2-4052-9a6d-071b25944fbf" />


Classic Notepad opens one local text file in one window. It keeps the classic menu bar, native file dialogs, Find, Replace and Go To. It adds dark mode, British English spell checking and support for very large text files. There are no tabs, cloud features or telemetry.

**Word Wrap starts on across all three platforms.** Use `Format > Word Wrap` to switch it off for the current session. On Windows, press `Alt+O` and then `W`. Wrapping changes how text is displayed. It never inserts line breaks in the file.

Current version [`1.3.2`](VERSION). The project uses C++17, CMake and native desktop controls.

| Platform | App | Toolkit |
| --- | --- | --- |
| Windows | `ClassicNotepad.exe` | Win32 |
| Linux | `ClassicNotepadGtk` | GTK4 with optional libspelling |
| macOS | `ClassicNotepadMac.app` | AppKit |

## Everyday editing on Windows and Linux

- Each launch opens its own window. Use `File > Open` to change documents in the current window. A leading `*` marks unsaved changes. New, Open and Exit prompt before discarding edits.
- Use `Ctrl+F` to find text, `F3` for the next match, `Ctrl+H` to replace and `Ctrl+G` to jump to a line. The status bar shows the logical line and column, character count, line endings and encoding.
- The Format menu changes the font and wrapping. The View menu toggles the status bar. Right-click for editing commands and spelling suggestions when available.
- Windows uses the standard Find and Replace dialogs and the system font picker. `F5` inserts the time and date. Page Setup and Print are available for ordinary documents.
- On Windows, switching Word Wrap keeps your selection, reading position and pending Undo. In an ordinary note, press `Ctrl+Z` to undo the last edit and press it again to redo that edit.

## Large files and very long lines

Classic Notepad automatically uses the large-file editor for files of **48 MiB or more**. A smaller Unicode file also uses it if any line reaches **131,072 native text units** (UTF-16 units on Windows, wide characters on Linux and macOS). This covers data such as a map polygon or a minified JSON file with millions of characters on one line.

- The wheel, arrows and page keys move through wrapped rows. The scrollbar can travel within a single long line, and the last page includes the end of the text. A distant scrollbar jump estimates where to begin wrapping, then measures the nearby text with the current font.
- The editor maps the file or a private snapshot, indexes it in bounded pieces and stores edits separately. It lays out just the text around the visible area. Find scans from your current position in the chosen direction.
- Large files support ASCII, UTF-8 with or without a BOM and UTF-16 LE with a BOM. Legacy ANSI files use the ordinary editor only, below the file size threshold.
- Clipboard operations are limited to 16 Mi UTF-16 units in this view. The default Undo budget is 64 MiB. Printing is unavailable for documents opened in this view, including smaller files with very long lines.
- Windows and macOS validate the file before replacing the current document. Linux can show the first indexed text while the rest is checked. Editing and saving wait for a complete index. When the current note has unsaved changes, Linux also validates the new file before switching.

The regression suite creates a 150 MiB, four-line coordinate file and checks scrolling, selection, editing and Undo deep inside the first line. The file is generated locally during the test.

## Linux GTK Target

See [Linux build and test instructions](docs/LINUX_BUILD_ENVIRONMENT.md) for Ubuntu and WSL. The GTK app uses `GtkTextBuffer` for ordinary notes and a drawing area for the shared large-file editor. The application icon is embedded in the executable. Install `libspelling-1-dev` and `hunspell-en-gb` for British English spelling. Appearance follows the desktop or the `CLASSIC_NOTEPAD_THEME` override (`system`, `light` or `dark`).

## macOS AppKit Target

The macOS target builds as `ClassicNotepadMac.app`. It opens one plain-text AppKit window and quits when the window closes. It supports command-line file open, missing-file creation prompts, unsaved-change prompts, Find/Find Next/Replace, Go To, word wrap, fonts, a status bar, and AppKit appearance overrides.

The File menu contains New, Open, Save, Save As, Page Setup, and Print. Quit lives in the standard application menu as `Quit Classic Notepad`.

Your Word Wrap choice carries across New and Open, including switches between editors. Toggling wrap preserves your reading position, selection and Undo history. Press `⌘Z` to undo in either editor and `⇧⌘Z` to redo in ordinary notes.

Ordinary notes use `NSTextView`. Files that meet either [size or line-length threshold](#large-files-and-very-long-lines) use the shared large-document piece tree. The Mac editor maps a private snapshot so later changes to the source file cannot disrupt editing. The snapshot uses a filesystem clone when available. A full copy needs temporary disk space equal to the source size.

The editor validates the entire large file before switching documents. It accepts ASCII, UTF-8 with or without a BOM, and UTF-16 LE with a BOM. Invalid input or an embedded NUL leaves the previous document open. Large-file saves stream the original encoding and use the dominant line ending for mixed input. Long operations pause editing and show a progress panel. You can cancel Open, Find, Replace All, or a save before it commits.

The large editor uses Core Text to measure nearby rows for drawing, mouse selection and spelling. You can drag the scrollbar within a long line, then change the font or window width without jumping back to an offscreen caret. Clipboard operations are limited to 16 Mi UTF-16 code units. If copying fails, Cut leaves the selection intact. Opening an ordinary note restores Page Setup and Print.

Required macOS tools:

- Xcode Command Line Tools. Install with `xcode-select --install`.
- CMake on `PATH`.
- Ninja is optional. If it is installed, `scripts/build-macos.sh` uses it; otherwise it uses Unix Makefiles.

Build and test on Apple Silicon:

```bash
scripts/build-macos.sh
scripts/test-macos.sh
file build-macos/TextConversionTests
```

Run the app:

```bash
open build-macos/ClassicNotepadMac.app
```

Run the shared macOS automation suite:

```bash
python3 tests/automation/run_automation_tests.py --binary build-macos/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac --platform macos
```

Run the tests from a logged-in macOS desktop session. `MacEditorTests` exercises AppKit input, scrolling, and file handling. Automation uses the AppKit editor with a private test clipboard. Windows are hidden by default except in tests that request a visible window. Pass `--visible` to watch the suite. Use `getLargeFileRange` to read bounded ranges of a large document.

The [150 MiB regression test](tests/automation/test_large_file_mode.py) scrolls within a 67 MiB line, crosses into the second line, reaches the end of the fourth and compares a saved Unicode edit with the source. See the [manual checks](docs/MACOS_LARGE_FILE_TEST_HANDOFF.md#reproduce-the-original-scrolling-bug) to repeat the test in a visible window.

The default macOS script build sets `CMAKE_OSX_ARCHITECTURES=arm64`. Universal builds can be requested explicitly:

```bash
scripts/build-macos.sh --build-dir build-macos-universal --universal
```

Build the current Release app in the default `build-macos/` directory:

```bash
scripts/build-macos.sh --configuration Release
```

Build the current universal Release app:

```bash
scripts/build-macos.sh --configuration Release --universal
lipo -archs build-macos/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac
```

Create a local signed universal zip package:

```bash
scripts/package-macos.sh --fresh
```

The package script builds `arm64;x86_64`, runs CTest, verifies the app binary with `lipo`, applies ad-hoc signing, runs the shared macOS automation suite, and writes a zip under `artifacts/macos/`. Both architectures target macOS 11.0 by default. The package is not notarized.

The app icon is generated at build time from `assets/icons/classic_notepad_large_transparent.png` into `classic_notepad.icns` and copied into the app bundle resources.

Verify the universal binary manually:

```bash
lipo -archs build-macos-universal/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac
```

## Text File Behavior

- New files use UTF-8 without a BOM and Windows (CRLF) line endings.
- Open detects UTF-8, UTF-8 with a BOM and UTF-16 LE with a BOM. For ordinary files with legacy text, Windows uses the system ANSI code page. Linux and macOS use Windows-1252. The large-file editors require valid Unicode.
- Save and Save As preserve the detected encoding and the CRLF, LF or CR line-ending style. Mixed files are labelled as mixed and use their dominant line ending on save.
- Windows, Linux and macOS write to a temporary file in the destination folder before replacing the original. The Linux writer follows existing symbolic links, preserves ordinary permission bits and refuses read-only files. New Linux files start with owner-only permissions.
- On macOS, if the final rename fails, the error reports the path of the complete recovery copy. The editor updates the document path and saved state only after replacement succeeds.

## Spell Checking

Classic Notepad uses platform spell-checking services. Windows uses the Windows Spell Checking API and tries to create an `en-GB` spell checker on startup. Linux/GTK uses `libspelling` with the system Hunspell/Enchant British English dictionary when `libspelling-1-dev` and `hunspell-en-gb` are installed. Both macOS editors use AppKit's `NSSpellChecker` with the British English dictionary when available.

If British English spell checking is installed, misspelled words in the visible editor area are underlined and right-clicking a marked word opens spelling suggestions.

If British English spell checking is not installed, the app keeps the editor fully usable without spell checking.

To install the language support on Windows 10 or Windows 11:

1. Open **Settings**.
2. Go to **Time & language > Language & region**.
3. Add or select **English (United Kingdom)**.
4. Install the language features that include basic typing or proofing support.
5. Restart Classic Notepad.

## Building on Windows

Install [Visual Studio Build Tools or Community](https://visualstudio.microsoft.com/downloads/) with **Desktop development with C++**, the MSVC x64/x86 tools, a Windows SDK and **C++ CMake tools for Windows**. The scripts support Visual Studio 2026, 2022 and 2019. They check for CMake on `PATH` and in the Visual Studio and standalone installation folders. Python 3 runs the automation tests.

The default Visual Studio Release build links the C++ runtime into `ClassicNotepad.exe`. You can copy the executable on its own. The editor, menus and scrollbars scale with the Windows system DPI.

To build and test in a separate folder without incrementing `VERSION`, run the following commands.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release -SkipVersionIncrement -BuildDirectory out\win
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Release -BuildDirectory out\win
.\out\win\Release\ClassicNotepad.exe
```

Both scripts default to `build`. The build script reuses a compatible Visual Studio generator. If CMake's cache belongs to another source folder, build folder, generator or platform, select a different `-BuildDirectory`. The script leaves the existing folder intact.

[VS Code](https://code.visualstudio.com/) with the C/C++ extension (`ms-vscode.cpptools`) is optional. The repository also recommends `ms-vscode.cmake-tools`.

## VS Code Setup

1. Install the required software above.
2. Open this repository folder in VS Code.
3. Accept the recommended extension prompt, or install the two recommended extensions manually from `.vscode/extensions.json`.
4. No CMake preset or Kit selection is required for F5 debugging; the repository tasks call the platform build scripts directly.
5. Press `Ctrl+Shift+B` to run the default **build debug** task.
6. Press `F5` and choose **Debug Classic Notepad (macOS)** or **Debug Classic Notepad (Windows)** if VS Code asks for a debug configuration.

The Windows F5 launch configuration runs the **build debug** task first:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Debug
```

The Windows debugger then launches:

```text
build\Debug\ClassicNotepad.exe
```

The macOS F5 launch configuration runs the **build macos debug** task first:

```bash
scripts/build-macos.sh --configuration Debug
```

The macOS debugger then launches:

```text
build-macos/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac
```

Useful VS Code tasks are already defined in `.vscode/tasks.json`:

- **build debug**: builds `ClassicNotepad.exe` and `TextConversionTests.exe` in Debug.
- **build release**: builds the Release configuration.
- **build macos debug** builds `ClassicNotepadMac.app`, `MacEditorTests`, `MacSpellingCompileTests`, and the shared test targets in Debug.
- **build macos release**: builds the macOS target in Release under `build-macos-release`.
- **package macos universal**: builds, signs, verifies, tests, and zips the universal macOS app.
- **test ordinary**: builds Debug, runs CTest, and then runs the Ordinary automation suite.
- **test extended**: builds Debug, runs CTest, and then runs the full automation suite.
- **test stress** / **test failure**: run the corresponding manifest-defined automation suite after the Debug build.
- **verify windows release ordinary**: performs a version-preserving Windows Release build and Ordinary automation run in a dedicated cache.
- **test macos debug**: builds macOS Debug and then runs CTest.
- **clean**: removes generated build output.

## Manual Build

From PowerShell in the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Debug
```

Run the app:

```powershell
.\build\Debug\ClassicNotepad.exe
```

Run tests after building:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Debug
```

On Windows, `test.ps1` runs CTest and the Ordinary automation suite by default. Select another explicit suite when needed:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Debug -Suite Stress
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Debug -Suite Failure
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Debug -Suite Full
```

The [suite manifest](tests/automation/test_suite_manifest.json) groups 125 tests into 41 Ordinary, 48 Stress and 36 Failure cases. Full includes all three groups. Platform-specific tests are skipped on other operating systems. Running `run_automation_tests.py` directly selects Full by default. Use `--list` to validate the manifest and see the selected tests without launching the app.

On Windows, the runner uses a separate desktop so tests can open menus without taking keyboard focus from your work. Pass `--visible` to the Python runner to watch the app on your current desktop. The menu tests direct key messages to the test window.

Run the Windows Release verification gate with Visual Studio 2026, 2022, or 2019 C++ x64 tools, CMake/CTest, and Python 3 available:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-windows-release.ps1 -Suite Ordinary
```

The gate builds Release, runs all registered CTest targets, and then runs the selected automation suite. Use `-Suite Stress`, `-Suite Failure`, or `-Suite Full` for the other manifest selections. It uses `build\windows-release-verification` and reuses it only when the CMake source/build paths, x64 platform, advertised and installed Visual Studio generator, and matching instance are compatible; unsafe reparse-point trees and incompatible caches are refused and retained. The gate records tool, source/binary, suite, step, manifest, and VERSION identities under `build\windows-release-verification-evidence`. If a child unexpectedly changes `VERSION`, the gate restores the original bytes and reports failure. The legacy `build.ps1 -Configuration Release` behavior is unchanged. The separate 700 MiB large-file performance command below is not part of the ordinary, stress, failure, or Full automation suites.

Run the repeatable Windows Release large-file acceptance test after a Release build. It creates and deletes a 700 MiB temporary UTF-8 CRLF fixture, verifies first usable display, background indexing, beginning/end access, source integrity, and working-set telemetry:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-large-file.ps1
```

Build and test the native GTK target under Ubuntu/WSL:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-ubuntu.ps1 -Distro Ubuntu-24.04
```

The Ubuntu build verifies the cross-platform shared core, console tests, and native GTK app target. Linux setup instructions live in [docs/LINUX_BUILD_ENVIRONMENT.md](docs/LINUX_BUILD_ENVIRONMENT.md).

When `libspelling-1-dev` and `hunspell-en-gb` are installed, the GTK target enables British English spelling through `libspelling`. If those packages are missing, the app still builds and runs with spelling reported as unavailable.

Run the Ubuntu GTK app from an Ubuntu shell:

```bash
cd /mnt/c/vibe/classicNotepad
./build-ubuntu/ClassicNotepadGtk
```

Force a deterministic Linux appearance without changing desktop or WSL settings:

```bash
CLASSIC_NOTEPAD_THEME=dark ./build-ubuntu/ClassicNotepadGtk
CLASSIC_NOTEPAD_THEME=light ./build-ubuntu/ClassicNotepadGtk
```

You can pass a first file path argument to open it through the shared document loader:

```bash
./build-ubuntu/ClassicNotepadGtk README.md
```

Run the Linux automation suite after building:

```powershell
wsl.exe -d Ubuntu-24.04 -- bash -lc "cd /mnt/c/vibe/classicNotepad && python3 tests/automation/run_automation_tests.py --binary build-ubuntu/ClassicNotepadGtk --platform linux"
```

Build a Release-style Linux target in a separate directory:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-ubuntu.ps1 -Distro Ubuntu-24.04 -BuildDir build-ubuntu-release -Configuration Release
```

Build release:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release
```

Windows Release builds through `scripts\build.ps1` increment the patch number in `VERSION` and embed it in the app. Debug builds, including F5 from VS Code, leave `VERSION` unchanged. To rebuild Windows Release without consuming a version number, add `-SkipVersionIncrement`. macOS and Linux builds embed the current `VERSION` value; bump `VERSION` before those Release builds when cutting a new release.

Clean generated files:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\clean.ps1
```

## Manual CMake Commands

To configure manually, choose a generator installed on your computer and supported by `cmake --help`. For Visual Studio 2026 use the following commands.

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

The corresponding generator names for earlier versions are `Visual Studio 17 2022` and `Visual Studio 16 2019`.

## Troubleshooting

### `CMake was not found`

Install **C++ CMake tools for Windows** from the Visual Studio Installer, or install CMake separately and add it to `PATH`.

### `No supported Visual Studio CMake generator was found`

Check that Visual Studio 2026, 2022 or 2019 has the **Desktop development with C++** workload and that the CMake on `PATH` supports the installed version.

### F5 says `cppvsdbg` is unknown

Install the VS Code **C/C++** extension by Microsoft. Its extension ID is `ms-vscode.cpptools`.

### The executable is missing

Run the default build task with `Ctrl+Shift+B` and read the terminal output. The expected debug executable is:

```text
build\Debug\ClassicNotepad.exe
```

### Spell checking is unavailable

On Windows, install **English (United Kingdom)** language support in Windows Settings, including typing or proofing features, then restart Classic Notepad.

On Ubuntu/WSL, install the documented spelling packages:

```bash
sudo apt-get update
sudo apt-get install -y libspelling-1-dev hunspell-en-gb
```

## Project Layout

```text
src/
  document.cpp, document.h       Document path, modified state, load/save behavior
  encoding.cpp, encoding.h       UTF-8, UTF-16 LE, and ANSI conversion
  line_endings.cpp, .h           Line-ending detection and conversion
  appearance.cpp, .h             Shared System/Light/Dark appearance state
  text_metadata.cpp, .h          Shared status metadata labels and character counts
  spell_text_utils.cpp, .h       Word range and spelling range helpers
  file_io.h, ansi_encoding.h     Platform seams used by the shared core
  large_document.cpp, .h         Large text storage, editing and search
  large_file_index.cpp, .h       Streaming index and encoding validation
  large_file_wrap.cpp, .h        Shared wrapped-row layout and scrolling
  platform/
    portable/                    Portable fallback file/ANSI helpers
    windows/
      app.cpp, app.h             Win32 application, menus, dialogs, editor, printing, theme, spell UI
      main.cpp                   Win32 entry point
      large_file_view.cpp, .h    Win32 view for large files and long lines
      spell_check.cpp, .h        Windows Spell Checking API wrapper
      resources.rc, resource.h   Menus, accelerators, dialogs, and version/icon resources
      win32_platform.h           Common Win32 compile definitions
    linux/
      gtk_app.cpp, .h            GTK application, menus, dialogs, editor, printing, status, appearance, and About UI
      gtk_actions.cpp, .h        GTK action and menu wiring
      gtk_automation.cpp, .h     Linux JSON-lines automation controller
      gtk_dialogs.cpp, .h        GTK file, find, replace, go-to, font, error, and About dialogs
      gtk_main.cpp               GTK entry point
      gtk_large_file_view.cpp, .h  GTK view for large files and long lines
      file_io_linux.cpp, atomic_save.h  Linux file operations
      gtk_spelling.cpp, .h       Optional GTK/libspelling British English spell service
    macos/
      Info.plist.in             macOS app bundle metadata template
      mac_app.mm, .h            AppKit application, menus, dialogs, editor, printing, status, appearance, and automation host adapter
      mac_automation.mm, .h     macOS JSON-lines automation controller
      mac_file_io.cpp, .h       Private snapshots, streaming saves, and atomic file replacement
      mac_large_file_view.mm, .h AppKit editor for mapped documents
      mac_main.mm               macOS entry point
      mac_text.h                UTF-16 conversion for AppKit ranges and the shared editor
      mac_appearance.mm, .h      AppKit appearance override and semantic text-view colors
      mac_spelling.mm, .h        AppKit spelling configuration helpers

assets/
  icons/                     Application icon resources

docs/
  README.md                  Build and test notes
  LINUX_BUILD_ENVIRONMENT.md Ubuntu/WSL setup and Linux verification commands
  MACOS_LARGE_FILE_TEST_HANDOFF.md  Remaining AppKit work and test cases

tests/
  text_conversion_tests.cpp   Console tests for text/document/spell utility behavior
  macos_editor_tests.mm       AppKit input, layout, and file safety tests
  large_file_wrap_tests.cpp   Wrapped scrolling and indexing boundaries
  linux_spelling_probe.cpp    Ubuntu-only libspelling/dictionary probe when available
  automation/                 Shared Windows/Linux/macOS semantic automation suite

scripts/
  build.ps1                  Configure and build with CMake
  build-ubuntu.ps1           Configure, build, and test under Ubuntu/WSL
  build-macos.sh             Configure and build the macOS AppKit target
  package-macos.sh           Build, ad-hoc sign, verify, test, and zip the universal macOS app
  test-macos.sh              Run macOS CTest targets
  test.ps1                   Run CTest and the selected Windows automation suite
  clean.ps1                  Remove generated build output
```

## Verification

The expected Windows verification pass is:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Debug
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Debug
python .\tests\automation\run_automation_tests.py --binary .\build\Debug\ClassicNotepad.exe --platform windows
```

There are 12 Windows CTest targets, including `LargeFileWrapTests`. The [historical Windows results](docs/WINDOWS_RELIABILITY_STATUS.md) refer to earlier binaries and their original test counts. They also list outstanding checks across Windows versions, display settings and real clipboard providers.

Linux GTK build and automation commands are:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-ubuntu.ps1 -Distro Ubuntu-24.04
wsl.exe -d Ubuntu-24.04 -- bash -lc "cd /mnt/c/vibe/classicNotepad && python3 tests/automation/run_automation_tests.py --binary build-ubuntu/ClassicNotepadGtk --platform linux"
```

The expected macOS verification pass is:

```bash
scripts/build-macos.sh
scripts/test-macos.sh
python3 tests/automation/run_automation_tests.py --binary build-macos/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac --platform macos
```

Release sanity checks:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release -SkipVersionIncrement
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test.ps1 -Configuration Release
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build-ubuntu.ps1 -Distro Ubuntu-24.04 -BuildDir build-ubuntu-release -Configuration Release
```

macOS Release sanity checks:

```bash
scripts/build-macos.sh --configuration Release --universal
scripts/test-macos.sh --configuration Release
lipo -archs build-macos/ClassicNotepadMac.app/Contents/MacOS/ClassicNotepadMac
```

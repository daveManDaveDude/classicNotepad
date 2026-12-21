# Classic Notepad 1.3.2 on macOS

## Handover for the Mac session

Bring the AppKit editor up to date with the Windows and Linux wrapping and long-line improvements. Keep the single-document window, simple menus and native Mac shortcuts. The most important case is a 150 MiB file with just four lines of coordinates. You should be able to read, scroll and edit anywhere in the first line.

The USB stick labelled `WIN11` contains the tested Windows and Linux builds in `ClassicNotepad-1.3.2`. The links below work from the repo copy of this note in `docs/`. The last section covers how to combine those builds with the new Mac package for a single GitHub release.

Start from the latest `origin/main`. Check for local work before updating your Mac checkout. A checkout containing this merge has both the AppKit work in `0226691` and the Windows/Linux work through `6cac104`. Both checks below should exit successfully.

```sh
git log -1 --oneline
git merge-base --is-ancestor 0226691 HEAD
git merge-base --is-ancestor 6cac104 HEAD
```

### What is already here

- The Mac app already has `NSTextView` for ordinary notes and `MacLargeFileView` for large documents. Preserve the private file snapshot, validation before switching documents, cancellable operations, atomic saves, recovery copies, visible spelling and Unicode-safe editing. The Mac sources and [AppKit tests](../tests/macos_editor_tests.mm) came through the merge unchanged.
- The shared core already includes faster forward and backward search, a single streaming indexer with line-ending counts, visual column seeks across tabs and Unicode, and [bounded wrapped layout](../src/large_file_wrap.h). Windows and Linux exercised this code. AppKit still needs a native build and visible testing on the Mac.

### Mac work to finish

1. **Start with Word Wrap on.** [mac_app.mm](../src/platform/macos/mac_app.mm) still initialises `_wordWrap` to false. Keep the user's choice across New, Open and switches between the two editors within a session. The Format menu and horizontal scroller should reflect the active mode.
2. **Route unusually long lines to the large-file view.** Keep the 48 MiB file-size rule. For smaller files, `Document::StagedLoad::NeedsLongLineEditor()` detects a line of at least 131,072 native text units and excludes legacy ANSI. Check the staged text before committing it in `loadPath:error:`. If a mapped open fails, the previous note, selection, Undo and unsaved changes must survive. Check that opening a small note again restores ordinary editing and printing.
3. **Keep the reader's position.** [mac_large_file_view.mm](../src/platform/macos/mac_large_file_view.mm) uses `_continuations`, `readRow:into:` and `revealCaret`. Test a viewport far from the caret. Wrap changes, font changes and resizing should keep the same text in view. Scrolling, mouse selection, spelling and keyboard navigation should agree on row boundaries. Compare `LargeFileWrap::Layout` in the [Windows](../src/platform/windows/large_file_view.cpp) and [GTK](../src/platform/linux/gtk_large_file_view.cpp) views. Keep drawing and hit testing bounded near the viewport. AppKit ranges and the piece tree both address UTF-16 units. Use [mac_text.h](../src/platform/macos/mac_text.h) at conversion boundaries.
4. **Preserve Undo.** Type or replace selected text, scroll away, toggle wrap twice, then use ⌘Z. Verify native redo with ⇧⌘Z in ordinary notes and the existing mapped Undo in large files. A view change must preserve the selection direction, text, saved state and Undo history. Check that wrapping never inserts hard line breaks.

### Reproduce the original scrolling bug

The [large-file test suite](../tests/automation/test_large_file_mode.py) already generates the exact fixture in `test_wrapped_four_huge_coordinate_lines_scroll_and_edit_in_place`. The four lines occupy 67, 46, 28 and 9 MiB. The ASCII text `deep-marker` starts at byte 35,651,584 on line one. Reuse that generator for the Mac test and a disposable copy for manual testing.

- Find the marker, select and replace it, then undo. Check the logical line stays at 1. Scroll a row and a page in each direction. Drag the thumb a third of the way down with the caret elsewhere. You should still be on line one. Cross into line two and back, then reach the last character of line four.
- Try wrap on and off, trackpad scrolling, a narrow window, tabs, emoji and a proportional font. Save As to a fresh Unicode path, reopen it, and compare the bytes with the expected output. Verify the source is untouched. Try cancellation and an invalid file while there are unsaved edits.
- Extend the coordinate test and `test_long_line_below_size_threshold_opens_edits_and_returns_to_native` to cover AppKit. The [Mac automation host](../src/platform/macos/mac_automation.mm) already supports `getLargeFileRange` and `getLargeFileState`. Add enough Mac viewport information to assert the visible text moved within the same logical line. The existing 48 MiB Mac test mostly covers short lines. Also enable the default-wrap assertion for macOS in [test_format_view_status.py](../tests/automation/test_format_view_status.py).

### Verify on a logged-in Mac

Run from the repo root with Xcode Command Line Tools, CMake and Python 3 installed. The separate build directory keeps earlier builds available.

```sh
build=build-macos-parity
scripts/build-macos.sh --build-dir "$build" --configuration Release --universal
scripts/test-macos.sh --build-dir "$build" --configuration Release
app="$build/ClassicNotepadMac.app"
binary="$app/Contents/MacOS/ClassicNotepadMac"
python3 tests/automation/run_automation_tests.py --platform macos --binary "$binary" \
  --json-results "$build/automation.json"
lipo -archs "$binary"
codesign --verify --deep --strict "$app"
open -n "$app"
```

Check both `arm64` and `x86_64` slices and retain the macOS 11 deployment target. Exercise the visible app with the keyboard and trackpad. Update the [platform notes](../README.md#macos-appkit-target) to describe the verified behaviour. Report the files changed, test results, manual checks, any remaining gaps and the path to the tested app.

### Prepare the three-platform release

The repository is [daveManDaveDude/classicNotepad](https://github.com/daveManDaveDude/classicNotepad). The Windows and Linux builds are Release x64 builds of version `1.3.2`. The planned tag is `v1.3.2`. No tag or release was made as part of the Windows/Linux merge.

1. Locate the USB folder. Adjust the mount point if macOS chose another name. Verify the files before using them and read `BUILD-INFO.txt` for the exact source commit and test results.

   ```sh
   usb="/Volumes/WIN11/ClassicNotepad-1.3.2"
   (cd "$usb" && shasum -a 256 -c SHA256SUMS)
   cat "$usb/BUILD-INFO.txt"
   ```

2. Run `scripts/package-macos.sh --build-dir build-macos-parity --fresh` from the repository root after the Mac work passes. It builds a universal Release app, runs CTest and automation, checks both architectures, ad-hoc signs the app and creates the ZIP. Confirm the packaged app opens. Describe the ad-hoc signature accurately in the release notes. The package is not notarised.
3. Compare the final release commit to the source commit in `BUILD-INFO.txt`. If shared code, platform sources, version, resources or build settings affecting Windows or Linux changed, rebuild and retest the affected assets before releasing. Mac-only changes can use the supplied archives. Check the final commit is on GitHub and check for an existing tag or draft.
4. When asked to publish, target the tested commit containing the Mac changes. Attach the three archives below to one GitHub release. If providing a checksum file, generate it over these three final archives. The USB checksum file also lists local handover files and predates the Mac build.

| Release asset | Source |
| --- | --- |
| `ClassicNotepad-1.3.2-Windows-x64.zip` | USB. Contains the standalone EXE and licence. |
| `ClassicNotepad-1.3.2-Linux-x86_64.tar.gz` | USB. Preserves the executable bit. Built on Ubuntu 24.04 with GTK4 and libspelling. See [Linux runtime packages](LINUX_BUILD_ENVIRONMENT.md#running-the-compiled-app). |
| `ClassicNotepadMac-1.3.2-Release-universal.zip` | Mac checkout under `artifacts/macos/`. |

The raw `ClassicNotepad.exe` and `ClassicNotepadGtk` on the stick are convenience copies. The two archives above contain those exact binaries. Verify these archive hashes against this note in Git before uploading.

```text
5bad709345367ee56be0ca51e5a4b21291b363e55c1b7c734d9065ea2b5a72ef  ClassicNotepad-1.3.2-Windows-x64.zip
cb49a283e360dbd7b130112c4b87370dcdec4774931e6c9d417def8f1b29ac24  ClassicNotepad-1.3.2-Linux-x86_64.tar.gz
```

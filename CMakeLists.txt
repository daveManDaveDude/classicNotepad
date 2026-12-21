cmake_minimum_required(VERSION 3.20)

set(CLASSIC_NOTEPAD_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
set(CLASSIC_NOTEPAD_VERSION "1.0.0")
set(CLASSIC_NOTEPAD_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/classic_notepad_large_transparent.ico")
set(CLASSIC_NOTEPAD_APP_ICON_PNG "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/classic_notepad_large_transparent.png")
set(CLASSIC_NOTEPAD_MAC_ICON_NAME "classic_notepad.icns")

if(EXISTS "${CLASSIC_NOTEPAD_VERSION_FILE}")
    file(READ "${CLASSIC_NOTEPAD_VERSION_FILE}" CLASSIC_NOTEPAD_VERSION)
    string(STRIP "${CLASSIC_NOTEPAD_VERSION}" CLASSIC_NOTEPAD_VERSION)
endif()

if(NOT CLASSIC_NOTEPAD_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "VERSION must contain a semantic version like 1.0.0")
endif()

set(CLASSIC_NOTEPAD_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(CLASSIC_NOTEPAD_VERSION_MINOR "${CMAKE_MATCH_2}")
set(CLASSIC_NOTEPAD_VERSION_PATCH "${CMAKE_MATCH_3}")

# Keep both slices of a universal build usable on the same macOS releases,
# independent of the SDK on the machine that packages the app.
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version" FORCE)
endif()

project(ClassicNotepad
    VERSION "${CLASSIC_NOTEPAD_VERSION}"
    LANGUAGES CXX
)

# Keep the Windows release self-contained. Respect an explicit toolchain
# override and leave the normal Visual Studio debug runtime in place.
if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")
endif()

configure_file(
    src/app_version.h.in
    "${CMAKE_CURRENT_BINARY_DIR}/generated/app_version.h"
    @ONLY
)

set(CLASSIC_NOTEPAD_SHARED_CORE_SOURCES
    src/ansi_encoding.h
    src/appearance.cpp
    src/appearance.h
    src/document.cpp
    src/document.h
    src/document_transition_coordinator.cpp
    src/document_transition_coordinator.h
    src/editor_text_semantics.h
    src/encoding.cpp
    src/encoding.h
    src/file_io.h
    src/inserted_text_validation.h
    src/line_endings.cpp
    src/line_endings.h
    src/large_text_width_summary.cpp
    src/large_text_width_summary.h
    src/large_text_summary.cpp
    src/large_text_summary.h
    src/large_file_index.cpp
    src/large_file_index.h
    src/large_document.cpp
    src/large_document.h
    src/large_file_wrap.cpp
    src/large_file_wrap.h
    src/spelling.cpp
    src/spelling.h
    src/spell_text_utils.cpp
    src/spell_text_utils.h
    src/text_metadata.cpp
    src/text_metadata.h
)

set(CLASSIC_NOTEPAD_PORTABLE_PLATFORM_SOURCES
    src/platform/portable/ansi_encoding_portable.cpp
    src/platform/portable/file_io_std.cpp
)

set(CLASSIC_NOTEPAD_WINDOWS_PLATFORM_SOURCES
    src/platform/windows/ansi_encoding_win32.cpp
    src/platform/windows/file_io_win32.cpp
    src/platform/windows/large_file_view.cpp
    src/platform/windows/large_file_view.h
    src/platform/windows/windows_save_transaction.cpp
    src/platform/windows/windows_save_transaction.h
    src/platform/windows/windows_mapped_source.cpp
    src/platform/windows/windows_mapped_source.h
    src/platform/windows/windows_text_boundary.cpp
    src/platform/windows/windows_text_boundary.h
    src/platform/windows/windows_spelling_occurrence.cpp
    src/platform/windows/windows_spelling_occurrence.h
    src/platform/windows/windows_menu_text.cpp
    src/platform/windows/windows_menu_text.h
)

set(CLASSIC_NOTEPAD_CORE_PLATFORM_SOURCES
    ${CLASSIC_NOTEPAD_PORTABLE_PLATFORM_SOURCES}
)

if(WIN32)
    set(CLASSIC_NOTEPAD_CORE_PLATFORM_SOURCES
        ${CLASSIC_NOTEPAD_WINDOWS_PLATFORM_SOURCES}
    )
elseif(APPLE)
    list(APPEND CLASSIC_NOTEPAD_CORE_PLATFORM_SOURCES
        src/platform/macos/mac_file_io.cpp
        src/platform/macos/mac_file_io.h
    )
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CLASSIC_NOTEPAD_CORE_PLATFORM_SOURCES
        src/platform/portable/ansi_encoding_portable.cpp
        src/platform/linux/atomic_save.h
        src/platform/linux/file_io_linux.cpp
    )
endif()

add_library(ClassicNotepadCore STATIC
    ${CLASSIC_NOTEPAD_SHARED_CORE_SOURCES}
    ${CLASSIC_NOTEPAD_CORE_PLATFORM_SOURCES}
)

target_compile_features(ClassicNotepadCore PUBLIC cxx_std_17)

target_include_directories(ClassicNotepadCore PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

if(WIN32)
    target_compile_definitions(ClassicNotepadCore PUBLIC
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
endif()

if(MSVC)
    target_compile_options(ClassicNotepadCore PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

if(WIN32)
    enable_language(RC)

    add_executable(ClassicNotepad WIN32
        "${CLASSIC_NOTEPAD_APP_ICON}"
        src/platform/windows/app.cpp
        src/platform/windows/app.h
        src/platform/windows/automation.cpp
        src/platform/windows/automation.h
        src/platform/windows/main.cpp
        src/platform/windows/spell_check.cpp
        src/platform/windows/spell_check.h
        src/platform/windows/resource.h
        src/platform/windows/resources.rc
        src/platform/windows/win32_platform.h
    )

    # Win32 fonts and control dimensions use the desktop's system DPI.
    set_property(TARGET ClassicNotepad PROPERTY VS_DPI_AWARE ON)

    target_include_directories(ClassicNotepad PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )

    target_link_libraries(ClassicNotepad PRIVATE
        ClassicNotepadCore
        comctl32
        comdlg32
        shell32
        user32
        gdi32
        ole32
        advapi32
        dwmapi
    )

    if(MSVC)
        target_compile_options(ClassicNotepad PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    set_target_properties(ClassicNotepad PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )

    set_property(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY
        VS_STARTUP_PROJECT ClassicNotepad
    )
endif()

enable_testing()

if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GTK4 QUIET IMPORTED_TARGET gtk4)
        pkg_check_modules(SPELLING QUIET IMPORTED_TARGET libspelling-1)
    endif()

    if(GTK4_FOUND)
        set(CLASSIC_NOTEPAD_GTK_SOURCES
            src/platform/linux/gtk_actions.cpp
            src/platform/linux/gtk_actions.h
            src/platform/linux/gtk_app.cpp
            src/platform/linux/gtk_app.h
            src/platform/linux/gtk_automation.cpp
            src/platform/linux/gtk_automation.h
            src/platform/linux/gtk_dialogs.cpp
            src/platform/linux/gtk_dialogs.h
            src/platform/linux/gtk_large_file_view.cpp
            src/platform/linux/gtk_large_file_view.h
            src/platform/linux/gtk_main.cpp
        )

        if(SPELLING_FOUND)
            list(APPEND CLASSIC_NOTEPAD_GTK_SOURCES
                src/platform/linux/gtk_spelling.cpp
                src/platform/linux/gtk_spelling.h
            )
        endif()

        add_executable(ClassicNotepadGtk
            ${CLASSIC_NOTEPAD_GTK_SOURCES}
        )

        target_compile_features(ClassicNotepadGtk PRIVATE cxx_std_17)

        target_include_directories(ClassicNotepadGtk PRIVATE
            "${CMAKE_CURRENT_BINARY_DIR}/generated"
        )

        # Keep the About icon available when the binary is moved out of the checkout.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CLASSIC_NOTEPAD_APP_ICON_PNG}")
        file(READ "${CLASSIC_NOTEPAD_APP_ICON_PNG}" icon_hex HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," icon_bytes "${icon_hex}")
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/app_icon.inc" CONTENT "${icon_bytes}\n")

        target_link_libraries(ClassicNotepadGtk PRIVATE
            ClassicNotepadCore
            PkgConfig::GTK4
        )

        if(SPELLING_FOUND)
            target_compile_definitions(ClassicNotepadGtk PRIVATE
                CLASSIC_NOTEPAD_HAS_LIBSPELLING=1
            )
            target_link_libraries(ClassicNotepadGtk PRIVATE
                PkgConfig::SPELLING
            )
        else()
            target_compile_definitions(ClassicNotepadGtk PRIVATE
                CLASSIC_NOTEPAD_HAS_LIBSPELLING=0
            )
            message(STATUS "libspelling-1 development package not found; building ClassicNotepadGtk without Linux spell checking.")
        endif()
    else()
        message(STATUS "GTK4 development package not found; skipping ClassicNotepadGtk target.")
    endif()

    if(SPELLING_FOUND)
        add_executable(LinuxSpellingProbe
            tests/linux_spelling_probe.cpp
        )

        target_compile_features(LinuxSpellingProbe PRIVATE cxx_std_17)

        target_link_libraries(LinuxSpellingProbe PRIVATE
            PkgConfig::SPELLING
        )

        add_test(NAME LinuxSpellingProbe COMMAND $<TARGET_FILE:LinuxSpellingProbe>)
    endif()
endif()

if(APPLE)
    enable_language(OBJCXX)
    find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
    find_library(CORETEXT_FRAMEWORK CoreText REQUIRED)
    find_library(COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)

    set(CLASSIC_NOTEPAD_MAC_ICON "${CMAKE_CURRENT_BINARY_DIR}/generated/${CLASSIC_NOTEPAD_MAC_ICON_NAME}")

    add_custom_command(
        OUTPUT "${CLASSIC_NOTEPAD_MAC_ICON}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate-macos-icon.py"
            --source "${CLASSIC_NOTEPAD_APP_ICON_PNG}"
            --output "${CLASSIC_NOTEPAD_MAC_ICON}"
        DEPENDS "${CLASSIC_NOTEPAD_APP_ICON_PNG}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate-macos-icon.py"
        VERBATIM
    )

    add_library(ClassicNotepadMacSpelling STATIC
        src/platform/macos/mac_appearance.h
        src/platform/macos/mac_appearance.mm
        src/platform/macos/mac_spelling.h
        src/platform/macos/mac_spelling.mm
    )

    target_compile_features(ClassicNotepadMacSpelling PUBLIC cxx_std_17)

    target_include_directories(ClassicNotepadMacSpelling PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )

    target_link_libraries(ClassicNotepadMacSpelling
        PUBLIC
        ${APPKIT_FRAMEWORK}
    )

    add_executable(ClassicNotepadMac MACOSX_BUNDLE
        "${CLASSIC_NOTEPAD_MAC_ICON}"
        src/platform/macos/Info.plist.in
        src/platform/macos/mac_app.h
        src/platform/macos/mac_app.mm
        src/platform/macos/mac_large_file_view.h
        src/platform/macos/mac_large_file_view.mm
        src/platform/macos/mac_text.h
        src/platform/macos/mac_automation.h
        src/platform/macos/mac_automation.mm
        src/platform/macos/mac_main.mm
    )

    target_compile_features(ClassicNotepadMac PRIVATE cxx_std_17)

    target_include_directories(ClassicNotepadMac PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )

    target_link_libraries(ClassicNotepadMac PRIVATE
        ClassicNotepadCore
        ClassicNotepadMacSpelling
        ${APPKIT_FRAMEWORK}
        ${CORETEXT_FRAMEWORK}
        ${COREGRAPHICS_FRAMEWORK}
    )

    set_source_files_properties("${CLASSIC_NOTEPAD_MAC_ICON}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources"
    )

    set_target_properties(ClassicNotepadMac PROPERTIES
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.classicnotepad.ClassicNotepad"
        MACOSX_BUNDLE_BUNDLE_NAME "Classic Notepad"
        MACOSX_BUNDLE_EXECUTABLE_NAME "ClassicNotepadMac"
        MACOSX_BUNDLE_ICON_FILE "${CLASSIC_NOTEPAD_MAC_ICON_NAME}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos/Info.plist.in"
    )

    add_executable(MacSpellingCompileTests
        tests/macos_spelling_compile.mm
    )

    target_link_libraries(MacSpellingCompileTests PRIVATE
        ClassicNotepadMacSpelling
        ClassicNotepadCore
    )

    add_test(NAME MacSpellingCompileTests COMMAND $<TARGET_FILE:MacSpellingCompileTests>)

    add_executable(MacEditorTests
        tests/macos_editor_tests.mm
        src/platform/macos/mac_large_file_view.mm
    )
    target_link_libraries(MacEditorTests PRIVATE ClassicNotepadCore ${APPKIT_FRAMEWORK}
        ${CORETEXT_FRAMEWORK} ${COREGRAPHICS_FRAMEWORK})
    add_test(NAME MacEditorTests COMMAND $<TARGET_FILE:MacEditorTests>)
endif()

add_executable(TextConversionTests
    tests/text_conversion_tests.cpp
)

target_link_libraries(TextConversionTests PRIVATE
    ClassicNotepadCore
)

if(MSVC)
    target_compile_options(TextConversionTests PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

add_test(NAME TextConversionTests COMMAND $<TARGET_FILE:TextConversionTests>)

add_executable(DocumentTransitionCoordinatorTests
    tests/document_transition_coordinator_tests.cpp
)

target_link_libraries(DocumentTransitionCoordinatorTests PRIVATE
    ClassicNotepadCore
)

if(MSVC)
    target_compile_options(DocumentTransitionCoordinatorTests PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

add_test(NAME DocumentTransitionCoordinatorTests COMMAND $<TARGET_FILE:DocumentTransitionCoordinatorTests>)

add_executable(LargeTextWidthSummaryTests
    tests/large_text_width_summary_tests.cpp
)

target_link_libraries(LargeTextWidthSummaryTests PRIVATE
    ClassicNotepadCore
)

if(MSVC)
    target_compile_options(LargeTextWidthSummaryTests PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

add_test(NAME LargeTextWidthSummaryTests COMMAND $<TARGET_FILE:LargeTextWidthSummaryTests>)

add_executable(LargeTextSummaryTests
    tests/large_text_summary_tests.cpp
)

target_link_libraries(LargeTextSummaryTests PRIVATE
    ClassicNotepadCore
)

if(MSVC)
    target_compile_options(LargeTextSummaryTests PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

add_test(NAME LargeTextSummaryTests COMMAND $<TARGET_FILE:LargeTextSummaryTests>)

add_executable(LargeFileWrapTests tests/large_file_wrap_tests.cpp)
target_link_libraries(LargeFileWrapTests PRIVATE ClassicNotepadCore)
if(MSVC)
    target_compile_options(LargeFileWrapTests PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME LargeFileWrapTests COMMAND $<TARGET_FILE:LargeFileWrapTests>)

add_executable(InsertedTextValidationTests
    tests/inserted_text_validation_tests.cpp
)

target_link_libraries(InsertedTextValidationTests PRIVATE
    ClassicNotepadCore
)

if(MSVC)
    target_compile_options(InsertedTextValidationTests PRIVATE
        /W4
        /permissive-
        /utf-8
    )
endif()

add_test(NAME InsertedTextValidationTests COMMAND $<TARGET_FILE:InsertedTextValidationTests>)

if(WIN32)
    add_executable(WindowsAnsiEncodingTests
        tests/windows/ansi_encoding_win32_tests.cpp
    )

    target_link_libraries(WindowsAnsiEncodingTests PRIVATE
        ClassicNotepadCore
    )

    if(MSVC)
        target_compile_options(WindowsAnsiEncodingTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME WindowsAnsiEncodingTests COMMAND $<TARGET_FILE:WindowsAnsiEncodingTests>)

    add_executable(WindowsMappedSourceTests
        tests/windows/mapped_source_win32_tests.cpp
    )

    target_link_libraries(WindowsMappedSourceTests PRIVATE
        ClassicNotepadCore
    )

    if(MSVC)
        target_compile_options(WindowsMappedSourceTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME WindowsMappedSourceTests COMMAND $<TARGET_FILE:WindowsMappedSourceTests>)

    add_executable(WindowsTextBoundaryTests
        tests/windows/text_boundary_win32_tests.cpp
    )

    target_link_libraries(WindowsTextBoundaryTests PRIVATE
        ClassicNotepadCore
    )

    if(MSVC)
        target_compile_options(WindowsTextBoundaryTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME WindowsTextBoundaryTests COMMAND $<TARGET_FILE:WindowsTextBoundaryTests>)

    add_executable(WindowsSpellingOccurrenceTests
        tests/windows/spelling_occurrence_win32_tests.cpp
    )

    target_link_libraries(WindowsSpellingOccurrenceTests PRIVATE
        ClassicNotepadCore
    )

    if(MSVC)
        target_compile_options(WindowsSpellingOccurrenceTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME WindowsSpellingOccurrenceTests COMMAND $<TARGET_FILE:WindowsSpellingOccurrenceTests>)

    add_executable(WindowsMenuTextTests
        tests/windows/menu_text_win32_tests.cpp
    )

    target_link_libraries(WindowsMenuTextTests PRIVATE
        ClassicNotepadCore
    )

    if(MSVC)
        target_compile_options(WindowsMenuTextTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME WindowsMenuTextTests COMMAND $<TARGET_FILE:WindowsMenuTextTests>)

    add_library(ClassicNotepadPortableCoreSmoke STATIC
        ${CLASSIC_NOTEPAD_SHARED_CORE_SOURCES}
        ${CLASSIC_NOTEPAD_PORTABLE_PLATFORM_SOURCES}
    )

    target_compile_features(ClassicNotepadPortableCoreSmoke PUBLIC cxx_std_17)

    target_include_directories(ClassicNotepadPortableCoreSmoke PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )

    target_compile_definitions(ClassicNotepadPortableCoreSmoke PUBLIC
        CLASSIC_NOTEPAD_PORTABLE_CORE_SMOKE=1
    )

    if(MSVC)
        target_compile_options(ClassicNotepadPortableCoreSmoke PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_executable(TextConversionPortableSmokeTests
        tests/text_conversion_tests.cpp
    )

    target_link_libraries(TextConversionPortableSmokeTests PRIVATE
        ClassicNotepadPortableCoreSmoke
    )

    if(MSVC)
        target_compile_options(TextConversionPortableSmokeTests PRIVATE
            /W4
            /permissive-
            /utf-8
        )
    endif()

    add_test(NAME TextConversionPortableSmokeTests COMMAND $<TARGET_FILE:TextConversionPortableSmokeTests>)
endif()

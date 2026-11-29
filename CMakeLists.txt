cmake_minimum_required(VERSION 3.25)

# Enable Objective-C++ when building on macOS so .mm files compile.
if(APPLE)
    project(ChaseMaker LANGUAGES C CXX OBJC OBJCXX VERSION 0.1.0)
else()
    project(ChaseMaker LANGUAGES C CXX VERSION 0.1.0)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Match vcpkg's runtime: dynamic CRT (/MD or /MDd).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

# macOS deployment target. arm64 minimum is 11.0 (Big Sur, first OS
# with Apple Silicon support). Must match VCPKG_OSX_DEPLOYMENT_TARGET
# in cmake/overlay-triplets/arm64-osx.cmake or vcpkg's static libs
# will be built against a different (typically newer) SDK and
# reference symbols missing on older macOS.
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0"
        CACHE STRING "Minimum macOS version" FORCE)
endif()

# ----- Dependencies -----
find_package(OpenEXR CONFIG REQUIRED)
find_package(Imath CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)

# ----- AE SDK location (gitignored, dropped in by user per third_party/README.md) -----
set(AE_SDK_ROOT "${CMAKE_SOURCE_DIR}/third_party/AfterEffectsSDK")
if(WIN32)
    set(AE_SDK_PLATFORM_DIR
        "${AE_SDK_ROOT}/Win/AfterEffectsSDK_25.6_61_win/ae25.6_61.64bit.AfterEffectsSDK")
elseif(APPLE)
    # Mac SDK extraction layout TBD; CI will need to set this.
    set(AE_SDK_PLATFORM_DIR
        "${AE_SDK_ROOT}/Mac/AfterEffectsSDK_25.6_61_mac/ae25.6_61.64bit.AfterEffectsSDK")
else()
    message(FATAL_ERROR "Unsupported platform; AE plugins are Windows + macOS only.")
endif()

set(AE_SDK_HEADERS   "${AE_SDK_PLATFORM_DIR}/Examples/Headers")
set(AE_SDK_UTIL      "${AE_SDK_PLATFORM_DIR}/Examples/Util")
set(AE_SDK_RESOURCES "${AE_SDK_PLATFORM_DIR}/Examples/Resources")

if(NOT EXISTS "${AE_SDK_HEADERS}/AE_Effect.h")
    message(FATAL_ERROR
        "After Effects SDK headers not found at:\n"
        "  ${AE_SDK_HEADERS}\n"
        "See third_party/README.md for SDK setup instructions.")
endif()

# ----- Build stamp generator -----
# Regenerates a one-define header on every build so the title bar
# can show the actual link-time, not the last time chase_maker.cpp
# was edited. Without this, __DATE__/__TIME__ in chase_maker.cpp
# only updates when that specific source file recompiles.
set(BUILD_STAMP_HEADER "${CMAKE_BINARY_DIR}/generated/chase_maker_build_stamp.h")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
add_custom_target(chase_maker_build_stamp ALL
    BYPRODUCTS "${BUILD_STAMP_HEADER}"
    COMMAND ${CMAKE_COMMAND}
        -DOUT=${BUILD_STAMP_HEADER}
        -P ${CMAKE_SOURCE_DIR}/cmake/gen_build_stamp.cmake
    COMMENT "Refreshing build stamp")

# ----- Plugin target -----
# AEGP panel plugin (not a PF effect). Matches the shape of
# Stardust_panel.aex / Element 3D's editor panel: registered via
# AEGP_PluginInitFuncPrototype, surfaces under AE's Window menu.
# Source files land in Bite 3.
add_library(ChaseMaker MODULE
    src/chase_maker.cpp
    src/hash.cpp
    src/exr_scan.cpp
    src/session_io.cpp
    src/ae_build.cpp
    src/chase_gen.cpp
    src/panel_ui.cpp
    src/version_check.cpp
    "${AE_SDK_UTIL}/AEGP_SuiteHandler.cpp"
    "${AE_SDK_UTIL}/AEFX_SuiteHelper.c"
    "${AE_SDK_UTIL}/MissingSuiteError.cpp"
)

if(WIN32)
    target_sources(ChaseMaker PRIVATE
        src/panel_renderer_win.cpp
        src/file_dialog_win.cpp)
elseif(APPLE)
    target_sources(ChaseMaker PRIVATE
        src/panel_renderer_mac.mm
        src/file_dialog_mac.mm)
endif()

target_include_directories(ChaseMaker PRIVATE
    "${AE_SDK_HEADERS}"
    "${AE_SDK_HEADERS}/SP"
    "${AE_SDK_RESOURCES}"
    "${AE_SDK_UTIL}"
    src
    "${CMAKE_BINARY_DIR}/generated"
)
add_dependencies(ChaseMaker chase_maker_build_stamp)

# Release version for the team "out of date" check (src/version_check.cpp).
# Set it ONLY for release builds, equal to the version given to IFTK:
#   cmake --preset win-x64-release -DCHASEMAKER_RELEASE_VERSION=0.9.3
# Empty = dev build: no check, no warning, never goes online.
set(CHASEMAKER_RELEASE_VERSION "" CACHE STRING
    "Release version built in for the IFTK update check (empty = dev build)")
if(CHASEMAKER_RELEASE_VERSION)
    set_source_files_properties(src/version_check.cpp PROPERTIES
        COMPILE_DEFINITIONS "IFTK_RELEASE_VERSION=\"${CHASEMAKER_RELEASE_VERSION}\"")
endif()

target_link_libraries(ChaseMaker PRIVATE
    OpenEXR::OpenEXR
    Imath::Imath
    imgui::imgui
)

if(WIN32)
    target_include_directories(ChaseMaker PRIVATE "${AE_SDK_HEADERS}/Win")
    target_compile_definitions(ChaseMaker PRIVATE MSWindows WIN32 _WINDOWS)
    set_target_properties(ChaseMaker PROPERTIES
        SUFFIX ".aex"
        PREFIX ""
    )

    # DX11 + DXGI for the ImGui DirectX backend.
    target_link_libraries(ChaseMaker PRIVATE d3d11 dxgi d3dcompiler)

    # ----- PiPL build pipeline (Windows) -----
    # Apple Resource (.r) -> .rr -> PiPLtool -> .rrc -> Windows .rc
    set(PIPL_INPUT  "${CMAKE_SOURCE_DIR}/src/chase_maker.r")
    set(PIPL_RR     "${CMAKE_BINARY_DIR}/chase_maker.rr")
    set(PIPL_RRC    "${CMAKE_BINARY_DIR}/chase_maker.rrc")
    set(PIPL_RC     "${CMAKE_BINARY_DIR}/chase_maker.rc")
    set(PIPLTOOL    "${AE_SDK_RESOURCES}/PiPLtool.exe")

    if(NOT EXISTS "${PIPLTOOL}")
        message(FATAL_ERROR "PiPLtool.exe not found at ${PIPLTOOL}")
    endif()

    # Need cmd.exe for shell redirect; CMake's command runner doesn't redirect.
    add_custom_command(
        OUTPUT "${PIPL_RC}"
        DEPENDS "${PIPL_INPUT}"
        COMMAND cmd.exe /c "cl.exe /nologo /I \"${AE_SDK_HEADERS}\" /EP \"${PIPL_INPUT}\" > \"${PIPL_RR}\""
        COMMAND "${PIPLTOOL}" "${PIPL_RR}" "${PIPL_RRC}"
        COMMAND cmd.exe /c "cl.exe /nologo /D MSWindows /EP \"${PIPL_RRC}\" > \"${PIPL_RC}\""
        COMMENT "Compiling PiPL"
    )

    target_sources(ChaseMaker PRIVATE "${PIPL_RC}")

elseif(APPLE)
    target_include_directories(ChaseMaker PRIVATE "${AE_SDK_HEADERS}/Mac")
    target_compile_definitions(ChaseMaker PRIVATE macintosh)

    # AE_GeneralPlugPanels.h pulls in <Cocoa/Cocoa.h> on Mac, so
    # anything that includes it has to be compiled as Objective-C++.
    set_source_files_properties(src/chase_maker.cpp PROPERTIES
        LANGUAGE OBJCXX)

    # The Mac panel renderer + file dialog use ObjC ARC for tidy
    # ownership of the MTKView / NSOpenPanel / delegate references
    # stored in C++ classes / autoreleasepool scopes.
    set_source_files_properties(
        src/panel_renderer_mac.mm
        src/file_dialog_mac.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc")

    # Build a proper .plugin bundle (not a bare .dylib). AE looks for
    # CFBundlePackageType = "eFKT" inside the bundle's Info.plist.
    set_target_properties(ChaseMaker PROPERTIES
        BUNDLE                    TRUE
        BUNDLE_EXTENSION          "plugin"
        OUTPUT_NAME               "ChaseMaker"
        MACOSX_BUNDLE_INFO_PLIST  "${CMAKE_SOURCE_DIR}/cmake/MacInfoPlist.in"
        MACOSX_BUNDLE_BUNDLE_NAME            "ChaseMaker"
        MACOSX_BUNDLE_GUI_IDENTIFIER         "io.github.thedavidcarney.ChaseMaker"
        MACOSX_BUNDLE_BUNDLE_VERSION         "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING   "${PROJECT_VERSION}"
    )

    # Frameworks: AppKit (Cocoa) for any native UI bridging, CoreFoundation
    # for A_UTF16Char path conversion in AEGP file-picker callbacks.
    # Metal/MetalKit/QuartzCore for the ImGui Metal renderer.
    # GameController is a link-only dependency: imgui_impl_osx.mm imports
    # <GameController/GameController.h> at the top of the file for
    # optional gamepad input, and the reference exists in the .o even
    # though our code never calls into GCController. The framework is
    # lazy-loaded by the OS — no runtime cost until something actually
    # uses it, which we don't. No way to drop the link without patching
    # ImGui upstream.
    target_link_libraries(ChaseMaker PRIVATE
        "-framework Cocoa"
        "-framework CoreFoundation"
        "-framework Metal"
        "-framework MetalKit"
        "-framework QuartzCore"
        "-framework GameController"
        "-framework UniformTypeIdentifiers"
    )

    # ----- PiPL build pipeline (macOS) -----
    # Same source .r file as Windows; compiled by Apple's Rez to a
    # .rsrc that ends up at Contents/Resources/ChaseMaker.rsrc inside
    # the bundle.
    set(PIPL_INPUT "${CMAKE_SOURCE_DIR}/src/chase_maker.r")
    set(PIPL_RSRC  "${CMAKE_BINARY_DIR}/ChaseMaker.rsrc")

    find_program(REZ_EXECUTABLE
        NAMES Rez
        PATHS /usr/bin /Applications/Xcode.app/Contents/Developer/usr/bin
        DOC "Apple Rez resource compiler (ships with Xcode CLT)")
    if(NOT REZ_EXECUTABLE)
        message(FATAL_ERROR
            "Rez not found. Install Xcode Command Line Tools (xcode-select --install).")
    endif()

    # Rez doesn't auto-define AE_OS_MAC, so pass it explicitly. -useDF
    # writes the resource map into the data fork; without it Rez uses
    # the legacy HFS resource fork, which file copies and the cmake
    # bundle install both strip.
    add_custom_command(
        OUTPUT "${PIPL_RSRC}"
        DEPENDS "${PIPL_INPUT}"
        COMMAND "${REZ_EXECUTABLE}"
                -useDF
                -d "AE_OS_MAC"
                -d "ARCH_64"
                -i "${AE_SDK_HEADERS}"
                -i "${AE_SDK_RESOURCES}"
                -o "${PIPL_RSRC}"
                "${PIPL_INPUT}"
        COMMENT "Compiling PiPL via Rez"
        VERBATIM)

    set_source_files_properties("${PIPL_RSRC}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources"
        GENERATED TRUE)
    target_sources(ChaseMaker PRIVATE "${PIPL_RSRC}")
endif()

# Quiet a few MSVC warnings the SDK headers trip but we can't fix.
if(MSVC)
    target_compile_options(ChaseMaker PRIVATE /W3)

    # Emit a matching PDB for the OPTIMIZED build too. Default
    # CMAKE_BUILD_TYPE=Release has no /Zi or linker /DEBUG, so AE
    # crash dumps of ChaseMaker.aex are unsymbolizable — we spent
    # many debugging cycles blind on exactly this. /Zi keeps full
    # optimization (it only adds debug info); the linker needs
    # /DEBUG to write the .pdb, and /DEBUG silently disables
    # /OPT:REF + /OPT:ICF, so we re-enable them to keep the shipped
    # binary byte-for-byte the same release build, just symbolized.
    # Scoped to non-Debug configs (Debug already has its own
    # debug-info flags from CMake's defaults).
    target_compile_options(ChaseMaker PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/Zi>)
    target_link_options(ChaseMaker PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/DEBUG>
        $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
        $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>)
endif()

# ----- Dev deploy (opt-in: `cmake --build --preset <p> --target deploy`) -----
# Mirrors EXRDemux. Normal builds copy nothing. The deploy target copies
# the build over the copy the team tool manager (IFTK) installs, so AE
# only ever sees one ChaseMaker. Don't deploy anywhere else: a second
# copy makes AE load the panel twice. Windows default is IFTK's shared
# MediaCore folder (every AE version loads it); on Mac IFTK installs per
# AE version, so set CHASEMAKER_DEPLOY_DIR to "<AE>/Plug-ins/NoSchmo".
# Mac: ad-hoc sign the bundle (codesign --force --deep --sign -) first.
if(WIN32)
    set(_cm_deploy_default "$ENV{ProgramFiles}/Adobe/Common/Plug-ins/7.0/MediaCore/NoSchmo")
else()
    set(_cm_deploy_default "")
endif()
set(CHASEMAKER_DEPLOY_DIR "${_cm_deploy_default}" CACHE PATH
    "Folder the deploy target copies the plugin into (IFTK's install folder)")
if(CHASEMAKER_DEPLOY_DIR)
    if(APPLE)
        add_custom_target(deploy
            COMMAND rm -rf "${CHASEMAKER_DEPLOY_DIR}/ChaseMaker.plugin"
            COMMAND ditto "$<TARGET_BUNDLE_DIR:ChaseMaker>" "${CHASEMAKER_DEPLOY_DIR}/ChaseMaker.plugin"
            DEPENDS ChaseMaker
            COMMENT "Deploying ChaseMaker.plugin to ${CHASEMAKER_DEPLOY_DIR}"
            VERBATIM)
    else()
        add_custom_target(deploy
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CHASEMAKER_DEPLOY_DIR}"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:ChaseMaker>" "${CHASEMAKER_DEPLOY_DIR}/ChaseMaker.aex"
            DEPENDS ChaseMaker
            COMMENT "Deploying ChaseMaker.aex to ${CHASEMAKER_DEPLOY_DIR}"
            VERBATIM)
    endif()
endif()

# ----- Tests -----
# Native test executable over the AE-free logic: metrics, hashing,
# chase generation, envelopes, session round-trips. No AE SDK, no
# ImGui, no GPU — runs in a fraction of a second from the build dir.
option(CHASEMAKER_BUILD_TESTS "Build the native logic tests" ON)

if(CHASEMAKER_BUILD_TESTS)
    add_executable(chasemaker_tests
        tests/test_main.cpp
        tests/test_timing_model.cpp
        tests/test_tag_chunks.cpp
        tests/test_export_naming.cpp
        tests/test_build_math.cpp
        tests/test_chase.cpp
        tests/test_contact_sheet.cpp
        tests/test_integration.cpp
        tests/test_pack.cpp
        tests/test_prune.cpp
        tests/test_scatter.cpp
        tests/test_sort_sources.cpp
        tests/test_metrics.cpp
        tests/test_exr_decode.cpp
        tests/test_sequence_resolve.cpp
        tests/test_session.cpp
        tests/test_skiplist.cpp
        tests/test_undo.cpp
        src/hash.cpp
        src/exr_scan.cpp
        src/session_io.cpp
        src/chase_gen.cpp
    )
    target_include_directories(chasemaker_tests PRIVATE src tests)
    # Real saved sessions live outside the repo history (gitignored,
    # large). Tests that use them skip when the folder is absent.
    target_compile_definitions(chasemaker_tests PRIVATE
        CM_TESTDATA_DIR="${CMAKE_SOURCE_DIR}/testdata"
        CM_TEST_TMP="${CMAKE_BINARY_DIR}/testtmp"
        CM_DIAG_DISABLE)
    target_link_libraries(chasemaker_tests PRIVATE
        OpenEXR::OpenEXR
        Imath::Imath
    )
    if(WIN32)
        target_compile_definitions(chasemaker_tests PRIVATE
            MSWindows WIN32 _WINDOWS NOMINMAX)
    endif()

    enable_testing()
    add_test(NAME logic COMMAND chasemaker_tests)
endif()

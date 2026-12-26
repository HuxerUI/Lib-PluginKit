# Lib-PluginKit

Lib-PluginKit lets a HuxerUI application install C++ plugin packages from local files or register iOS App Extensions. A host registers typed extension points and approves an execution mode for each installed plugin. It calls the same interface with `handle->Method()` in either mode, supporting asynchronous `Task` calls, concurrent background-thread synchronous C++ calls, embedded remote UI `View`s, and headless `Subscription<T>` background engines. In-process plugins use native C++ calls. Worker plugins run in a separate, windowless HuxerUI Runtime over a single multiplexed IPC channel.

Worker execution provides process fault isolation for trusted plugins. Workers run with the application's user permissions. [Run the CSV example](#run-the-csv-example) to try both modes, streams, callbacks, and settings with independently built packages.

[Host SDK](#publish-an-extension-sdk) · [Plugin build](#build-a-plugin) · [Host calls](#install-and-call-from-the-host) · [Worker types](#worker-interface-types) · [Settings](#resources-and-settings) · [Package lifecycle](#manage-the-package-lifecycle)

## Requirements

| Platform | HuxerUI CLI `--abi` | PluginKit v1 manifest `target` | Plugin library |
| --- | --- | --- | --- |
| Windows | `x86_64` | `windows-x86_64-msvc` | `plugin.dll` |
| macOS | `arm64` | `macos-arm64` | `plugin.dylib` |
| macOS | `x86_64` | `macos-x86_64` | `plugin.dylib` |
| Linux | `x86_64` | `linux-x86_64-gnu` | `plugin.so` |
| Linux | `aarch64` | `linux-aarch64-gnu` | `plugin.so` |
| Android | `arm64-v8a` | `android-arm64-v8a` | `plugin.so` |
| Android | `x86_64` | `android-x86_64` | `plugin.so` |
| iOS | — | `ios-arm64` | ExtensionKit `.appex` |

HuxerUI can select both macOS slices for a universal app build from a source SDK and universal dependencies. Each PluginKit v1 package targets one ABI.

Build with CMake 3.24 or newer and a C++20 toolchain. On desktop, use a shared HuxerUI SDK that provides `Resources::OpenPackage()` and the callback-backed stream factories. Use a HuxerUI CLI with `--config` support. Build the host, worker, and plugins against the same SDK, ABI, and build configuration. Set `HUXERUI_HOME` to the installed SDK prefix or expose it through CMake's package search. In-process plugins also share the host's active HuxerUI application. PluginKit's ABI and worker protocol are v1.

Use an x64 Visual Studio developer shell for standalone Windows CMake builds, a toolchain with C++20 `<stop_token>` support on macOS, and the OpenSSL development files on Linux.

| Where | Include |
| --- | --- |
| Host application | `<huxerui/pluginkit.h>` and the generated `.host.h` files for its contracts |
| Plugin implementation | `<huxerui/pluginkit/plugin.h>` and the generated `.bindings.h` files for its contracts |
| Shared interface declaration | `<huxerui/pluginkit/contract.h>` and the HuxerUI and C++ headers used by the interface |

The `pluginkit` namespace is nested in `huxerui`.

## Publish an extension SDK

The host owns the interface and the extension point. An `ExtensionPoint<T>` gives a host feature a stable name and associates it with `T`. A plugin manifest uses that point name to declare each implementation. In this example, save the following header as `sdk/text_formatter.h` in the host project.

```cpp
#pragma once

#include <huxerui/pluginkit/contract.h>
#include <huxerui/task.h>
#include <string>

namespace formatter_sdk {

using namespace huxerui;

struct FormatRequest {
  std::string text;
};

class HPK_REMOTE TextFormatter {
public:
  virtual ~TextFormatter() = default;

  virtual std::string Name() const = 0;
  virtual Task<std::string> Format(FormatRequest request) = 0;
};

inline constexpr pluginkit::ExtensionPoint<TextFormatter> Formatters{
    "example.text-formatters"};

}
```

`HPK_REMOTE` marks an interface for automatic binding generation. The default contract ID is `cpp.` followed by the SHA-256 of the qualified C++ name, here `formatter_sdk::TextFormatter`. The default version is `1`. To set both explicitly, use `class HPK_REMOTE_CONTRACT("example.text-formatter", 2) TextFormatter`. The generated contract also includes the fingerprint used to check both ends. The point ID `example.text-formatters` is the name used by plugin manifests.

### Add PluginKit to the host build

In the host's existing desktop HuxerUI project, select the shared SDK before creating the application target. For an installed SDK, use `find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared)`. With a source SDK, enable the shared build and disable the static build for this app. The following example adds PluginKit to an existing `viewer` target and pins a commit that includes the prebuilt host tools.

```cmake
huxerui_use_library(viewer TARGET HuxerUI::PluginKit
    URL "https://github.com/HuxerUI/Lib-PluginKit.git"
    COMMIT "717625d9a3bc2b123861fa8080d3f815df55cab7")

hpk_add_sdk(viewer HEADERS sdk)
hpk_use_worker(viewer)
```

For a local checkout, replace `URL` and `COMMIT` with `PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Lib-PluginKit"`. Both forms can [use the prebuilt host tool](#use-the-prebuilt-host-tool).

Building `viewer` also builds `viewer-plugin-sdk`. `HEADERS` accepts files and directories at any depth under the publication base. Directory entries recursively select `.h`, `.hh`, `.hpp`, and `.hxx` files. A file entry selects that file. Relative inputs resolve from the current CMake source directory. Repeated selections of the same file are deduplicated.

Each selected file is published relative to the base directory. A single directory entry serves as its own base by default. Multiple entries or a single file default to the current CMake source directory. Set `BASE_DIRECTORY` to preserve a different shared layout. The following call publishes `text_formatter.h`, `types/…`, and `services/public/…` at the SDK root.

```cmake
hpk_add_sdk(viewer
    HEADERS sdk/text_formatter.h sdk/types sdk/services/public
    BASE_DIRECTORY sdk
)
```

Each header with marked interfaces gets one `.bindings.h`, one `.host.h`, and one `.contract.json` array describing its contracts. Include the callback headers used by those interfaces in `HEADERS` so the generator can resolve the bindings from their published paths. Conflicting output paths report both source files. Use `CLANG_OPTIONS` for additional include paths or defines needed to parse the SDK headers.

Distribute `plugin-sdk/viewer/Release` from the host build directory for a Release build. It also contains the PluginKit headers, `PluginKit.cmake`, and `cpp-abi.txt`. Set `OUTPUT_DIRECTORY` to choose a different location outside the scanned header directories. [CSV host build](examples/preview/CMakeLists.txt)

For an app consuming a pre-generated SDK, add its include directory. A build that only publishes native headers or consumes pre-generated bindings can set `HPK_BUILD_GENERATOR=OFF`. Call `hpk_use_worker()` for worker support. It stages `hpk-worker` beside the executable in the build tree and registers it and the shared HuxerUI runtime for app packaging. On macOS, apply the app's signing and Library Validation policy to the process that loads the plugin.

For in-process-only interfaces, select the header through `HEADERS` and provide `Contract<T>::Info` in the shared SDK. Give it a contract ID, positive version, and a 64-character lowercase hexadecimal fingerprint. Use the same `ExtensionPoint<T>` and `BindExtension` APIs. These interfaces can use native C++ signatures and need a virtual destructor. Publish such packages with `"execution_modes": ["in_process"]`.

### Use the prebuilt host tool

CMake automatically uses the `hpk` executable from `prebuilt/hpk/<host>/` when its source fingerprint matches the PluginKit checkout. The desktop manifest targets in the platform table are also the host directory names. Select the directory for the build machine, including when targeting Android or iOS. For shell commands, call the executable by path or add its directory to `PATH`. Windows names the executable `hpk.exe`. PluginKit and its worker still build against the application's target SDK.

CMake builds `hpk` from source when it has no matching prebuilt executable. Set `HPK_HOST_TOOL` as a CMake cache or environment variable to use a particular executable, or set `HPK_USE_PREBUILT_HOST_TOOL=OFF` to build from source.

`hpk gen` and `hpk abi` require LLVM 18 or newer with Clang, libclang, and the Clang resource headers. Add LLVM's `bin` directory to `PATH` or set `HPK_LLVM_ROOT` to the LLVM prefix. Building the generator from source also requires the `clang-c` development headers. On Windows, use a Clang version compatible with the installed MSVC headers. The prebuilt workflow verifies with LLVM 22.1.1. `hpk pack` and `hpk bundle` run without LLVM. The Linux prebuilt tools require desktop runtime libraries including GTK 4, libsoup, and OpenSSL.

PluginKit's [prebuilt workflow](.github/workflows/prebuilt-hpk.yml) builds each `hpk` with the static SDK, verifies it, and commits the executables and fingerprints after successful default-branch builds.

## Build a plugin

Implement the SDK interface in a separate project. This `ascii_formatter.cpp` binds one factory and reads its saved setting through the optional `PluginContext` constructor.

```cpp
#include "text_formatter.bindings.h"
#include <huxerui/pluginkit/plugin.h>
#include <utility>

using namespace huxerui;
namespace hpk = pluginkit;

class AsciiFormatter final : public formatter_sdk::TextFormatter {
public:
  explicit AsciiFormatter(const hpk::PluginContext& context)
      : uppercase_(std::get<std::string>(context.Settings().at("letter_case")) == "upper") {}

  std::string Name() const override { return "ASCII Formatter"; }

  Task<std::string> Format(formatter_sdk::FormatRequest request) override {
    if (uppercase_) {
      for (auto& ch : request.text) {
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
      }
    }
    co_return std::move(request.text);
  }

private:
  bool uppercase_;
};

HPK_EXPORT_PLUGIN(nullptr, nullptr,
    hpk::BindExtension<formatter_sdk::TextFormatter, AsciiFormatter>(formatter_sdk::Formatters))
```

Save this package declaration as `plugin.json.in`. Use one `extensions` entry per exported factory. A package can contain several factories for the same point and factories for different points. For each point, keep the manifest entries and their matching `BindExtension` calls in the same order.

```json
{
  "schema_version": 1,
  "id": "example.ascii-formatter",
  "version": "0.1.0",
  "name": "ASCII Formatter",
  "target": "@package_target@",
  "execution_modes": ["in_process", "worker_process"],
  "cpp_abi": "@cpp_abi@",
  "extensions": [
    {"point": "example.text-formatters"}
  ],
  "settings": [
    {
      "key": "letter_case",
      "type": "enum",
      "title": "Letter case",
      "default": "preserve",
      "options": [
        {"value": "preserve", "title": "Preserve"},
        {"value": "upper", "title": "Uppercase"}
      ]
    }
  ]
}
```

Use stable plugin and point IDs up to 128 characters long, starting with a lowercase ASCII letter or digit. The rest can also contain dots, underscores, and hyphens. `metadata` is an optional JSON object interpreted by the host. For example, the CSV host uses it to select a factory by file suffix. The loader checks all factory contracts against the host SDK before activating the package.

Use `PluginKit.cmake` from the published SDK in the standalone plugin project. Define a shared or module library with CMake, then pass that target to `hpk_add_plugin()`. It adds the SDK include path and HuxerUI runtime, fills `@package_target@` and `@cpp_abi@` in the manifest template, and creates a package target. The package stages the target's library under the filename expected by PluginKit. `SDK` defaults to the directory containing the included module and accepts an explicit path when needed.

```cmake
cmake_minimum_required(VERSION 3.24)
project(AsciiFormatter LANGUAGES CXX)

set(HUXERUI_HOME "$ENV{HUXERUI_HOME}" CACHE PATH "HuxerUI SDK directory")
if (ANDROID)
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS static HINTS "${HUXERUI_HOME}"
        NO_CMAKE_FIND_ROOT_PATH)
else ()
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared HINTS "${HUXERUI_HOME}")
endif ()
set(FORMATTER_SDK "$ENV{FORMATTER_SDK}" CACHE PATH "Published formatter SDK directory")
include("${FORMATTER_SDK}/PluginKit.cmake")

add_library(ascii_formatter SHARED ascii_formatter.cpp)
hpk_add_plugin(ascii_formatter MANIFEST plugin.json.in)
```

### Build the plugin directory

Use `hpk pack` in a HuxerUI CMake project with the CLI platform files. Set `FORMATTER_SDK` to the absolute path of the published SDK in the example above. The commands below assume `hpk` and `huxerui` are on `PATH`.

```sh
hpk pack linux
hpk pack windows --abi x86_64 --target ascii_formatter
```

`hpk pack` calls `huxerui build` with the requested platform and build options, defaulting to `--config release`. For Android it also completes the registered CMake package targets after the CLI build. It selects a package staged by the current build. When the build produces several packages, use `--target` with the name passed to `hpk_add_plugin()`. Build one platform and ABI per package.

On success the last line of output is a JSON object with the absolute `path`, CMake `target`, package `id`, `version`, and SHA-256 `digest`. The tool validates the chosen directory and computes the same payload digest as `InspectPackage()`. It covers the manifest, the plugin library, and the contents and paths under `resources/`. Finish any signing that modifies the library before computing the digest.

For a standalone CMake build, build the package target directly.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFORMATTER_SDK="<published SDK directory>"
cmake --build build --target ascii_formatter-package
```

The standalone build stages `build/packages/ascii_formatter/Release`. The host accepts that directory or the directory reported by `hpk pack`. It contains `plugin.json`, the library named for the target, and `resources/` when declared.

Use `HPK_EXPORT_PLUGIN(OnActivate, OnDeactivate, ...)` with hooks of signature `void(const PluginContext&)` when the package needs activation or teardown work. Use `nullptr` for an omitted hook. An activation calls `OnActivate` once, then shares one context across its factories, instances, and `OnDeactivate`. Desktop worker mode uses one process per active package. Android assigns packages to its Service process pool. On orderly teardown, PluginKit destroys the instances before calling `OnDeactivate`.

The [standalone CSV plugin](examples/csv_import/plugin/CMakeLists.txt) publishes several factories and packages compiled HuxerUI resources.

### Ship a plugin with a desktop app

Use a checkout that includes `hpk_bundle_plugin()` for this workflow. After `hpk_add_sdk(viewer HEADERS sdk)` and before `huxerui_configure_project_app(viewer)`, add the plugin to the same build.

```cmake
add_library(ascii_formatter SHARED plugins/ascii_formatter.cpp)
hpk_add_plugin(ascii_formatter SDK_TARGET viewer MANIFEST plugins/plugin.json.in)
hpk_bundle_plugin(viewer TARGET ascii_formatter)
```

`SDK_TARGET` selects the SDK producer in place of a published `SDK` path. The plugin depends on `viewer-plugin-sdk`. Its manifest gets the generated ABI stamp at build time. Keep the manifest ID fixed at configure time. To ship an existing package directory, use `hpk_bundle_plugin(viewer PACKAGE path/to/package)` instead of creating the library target.

The build stages each ID under `plugins/` beside the executable on Windows and Linux or under `Contents/PlugIns/` for a macOS app. `OUTPUT_DIRECTORY` overrides the build-tree plugin root for a custom layout or a test. With `HUXERUI_PACKAGE`, HuxerUI installs the manifest, native module and optional resources in the application layout. A macOS staging build ad-hoc signs a module that lacks a valid signature. Apply the app's distribution signing policy for release builds.

At startup, [synchronize the shipped packages](#synchronize-bundled-plugins) with the writable profile. The build leaves their execution modes and service grants to the host.

### Bundle several targets

Collect the directories produced by `hpk pack` or bundles for the same plugin ID and release, including artifacts from other build machines. Pass individual package directories, parent directories containing packages, and bundle files in any combination.

```sh
hpk bundle artifacts/warm
hpk bundle artifacts/warm --output dist/warm-tone.effect --platform windows,android
hpk bundle artifacts/warm --package-target android-arm64-v8a,macos-arm64
hpk bundle windows.hpk macos.hpk artifacts/android-arm64-v8a --output dist/warm-tone.hpk
```

With no filter, `--platform all` includes every target present in the inputs. A platform list includes all supplied ABIs for those platforms. Use `--package-target` instead to select exact values from the manifests. A requested platform or target must exist in the inputs. Each selected target must be unique and carry the same plugin ID and version. For each input bundle, `hpk` checks the payload digest, target, and identity of every selected entry against its index. The output is a new bundle containing the combined index and selected payloads. The publisher adds any supporting files and signs the final bundle. The default output is `<id>-<version>.hpk` in the current directory. `--output` accepts any suffix and preserves an existing file.

The output is ZIP with a root `bundle.json`. Its version 1 fields are `schema_version`, `id`, `version`, and `targets`. The `targets` object maps each manifest target to the SHA-256 digest of its directory package, stored under `targets/<target>/`. During inspection and installation, PluginKit matches the running process ABI and extracts only the corresponding target. The index is limited to 64 KiB, the archive to 8 GiB and 100,000 entries, and the selected output to 1 GiB.

### Build a release bundle in CI

Save this as `.github/workflows/plugin-bundle.yml` in the plugin repository. It assumes the root is a HuxerUI CMake project with the CLI platform files and an `ascii_formatter` package target. Each build runner needs `huxerui`, Python, and the target toolchain. Set the repository variables named in the matrix to the absolute paths of the published Release SDKs for those targets. The Android runner also needs the Android SDK and NDK. The Linux release runner needs the prebuilt tool's runtime libraries.

Each job checks out the pinned PluginKit commit to run its prebuilt tool. The build jobs upload the directories reported by `hpk pack`. The release job downloads them and uploads one combined bundle. Extend the matrix with more ABIs and select the `hpk` executable for each runner's own architecture. [Self-hosted runner labels](https://docs.github.com/en/actions/how-tos/manage-runners/self-hosted-runners/use-in-a-workflow#using-default-labels-to-route-jobs)

```yaml
name: Plugin bundle

on:
  workflow_dispatch:
  push:
    tags: ["v*"]

env:
  PLUGINKIT_COMMIT: 717625d9a3bc2b123861fa8080d3f815df55cab7

jobs:
  pack:
    strategy:
      matrix:
        include:
          - runner: [self-hosted, windows, x64]
            platform: windows
            abi: x86_64
            hpk: windows-x86_64-msvc/hpk.exe
            sdk: FORMATTER_SDK_WINDOWS_X86_64
          - runner: [self-hosted, macOS, ARM64]
            platform: macos
            abi: arm64
            hpk: macos-arm64/hpk
            sdk: FORMATTER_SDK_MACOS_ARM64
          - runner: [self-hosted, linux, x64]
            platform: linux
            abi: x86_64
            hpk: linux-x86_64-gnu/hpk
            sdk: FORMATTER_SDK_LINUX_X86_64
          - runner: [self-hosted, linux, x64]
            platform: android
            abi: arm64-v8a
            hpk: linux-x86_64-gnu/hpk
            sdk: FORMATTER_SDK_ANDROID_ARM64_V8A
    runs-on: ${{ matrix.runner }}
    steps:
      - uses: actions/checkout@v7
      - uses: actions/checkout@v7
        with:
          repository: HuxerUI/Lib-PluginKit
          ref: ${{ env.PLUGINKIT_COMMIT }}
          path: .pluginkit-tools
      - name: Build target package
        id: pack
        shell: python
        env:
          PACKAGE_PLATFORM: ${{ matrix.platform }}
          PACKAGE_ABI: ${{ matrix.abi }}
          HPK_EXECUTABLE: ${{ matrix.hpk }}
          FORMATTER_SDK: ${{ vars[matrix.sdk] }}
        run: |
          import json
          import os
          import subprocess
          import sys
          from pathlib import Path

          tools = Path(os.environ["GITHUB_WORKSPACE"]) / ".pluginkit-tools" / "prebuilt" / "hpk"
          hpk = tools / os.environ["HPK_EXECUTABLE"]
          pack = subprocess.run(
              [str(hpk), "pack", os.environ["PACKAGE_PLATFORM"],
               "--abi", os.environ["PACKAGE_ABI"], "--config", "release",
               "--target", "ascii_formatter"],
              stdout=subprocess.PIPE,
          )
          sys.stdout.buffer.write(pack.stdout)
          pack.check_returncode()
          package = json.loads(pack.stdout.splitlines()[-1])
          with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as output:
              print(f"directory={package['path']}", file=output)

      - uses: actions/upload-artifact@v7
        with:
          name: package-${{ matrix.platform }}-${{ matrix.abi }}
          path: ${{ steps.pack.outputs.directory }}
          include-hidden-files: true
          if-no-files-found: error
          overwrite: true

  release:
    needs: pack
    runs-on: [self-hosted, linux, x64]
    steps:
      - uses: actions/checkout@v7
        with:
          repository: HuxerUI/Lib-PluginKit
          ref: ${{ env.PLUGINKIT_COMMIT }}
          path: .pluginkit-tools
      - uses: actions/download-artifact@v8
        with:
          pattern: package-*
          path: ${{ runner.temp }}/plugin-package-inputs
          merge-multiple: false

      - name: Combine target packages
        run: >
          "$GITHUB_WORKSPACE/.pluginkit-tools/prebuilt/hpk/linux-x86_64-gnu/hpk"
          bundle "$RUNNER_TEMP/plugin-package-inputs"
          --output "$RUNNER_TEMP/plugin-release/ascii-formatter.hpk"

      - uses: actions/upload-artifact@v7
        with:
          name: ascii-formatter-bundle
          path: ${{ runner.temp }}/plugin-release/ascii-formatter.hpk
          if-no-files-found: error
          overwrite: true
```

The separate download directories keep each target's `plugin.json`, library, and resources together. If your build jobs already produce individual bundles, upload those files and pass their downloaded paths to the same `hpk bundle` command. Apply any publisher signing to the combined bundle before uploading it.

## Android integration

Android uses an installed static HuxerUI SDK without modifying its files. PluginKit builds `libhpk_runtime.so` from the SDK archive and redirects the participating CMake targets to that shared owner. The app and its worker processes each have their own HuxerUI Runtime; plugin libraries in a process use that process's Runtime. The APK supplies the common runtime, `libhpk_android.so`, and `libc++_shared.so`.

Set `huxeruiStl=c++_shared` in the app's `platform/android/gradle.properties`. `hpk_use_worker(app)` includes the runtime integration. An in-process-only host can call `hpk_use_runtime(app)` instead. Keep other native libraries on the same C++ runtime. The published plugin SDK includes its ABI-specific runtime under `runtime/<abi>/` for linking independently built plugins. `hpk_add_plugin()` uses that library; installable plugin packages exclude the common runtime and STL. Both Android execution modes check the published runtime build identity.

Call the Java bootstrap from `Application.attachBaseContext` before loading the host application library. Replace the template's unconditional static native-library initializer with this branch:

```java
@Override
protected void attachBaseContext(Context base) {
    super.attachBaseContext(base);
    if (!PluginKit.initializeProcess(this)) {
        System.loadLibrary(BuildConfig.HUXERUI_APP_LIBRARY);
    }
}
```

Import `org.huxerui.lib.pluginkit.PluginKit`. If the Application also overrides `onCreate`, skip host-only work when `PluginKit.isWorkerProcess()` returns true. The worker branch declares its own empty application and uses the SDK's existing windowless Android initialization. The host application library is not loaded into workers.

Construct `PluginManager` with `RuntimeDesc::Android()` to enable the Android backend, or `std::nullopt` to disable it. The same synchronous `CreateExtension`, `CreateExtensions`, and `GetService` APIs apply. Binder bootstrap callbacks run independently of the main-thread ServiceConnection callback, so cold synchronous creation does not wait for that callback. Business calls, streams, and callbacks use independent package socket channels and the existing v1 protocol. Task dispatch can interleave across packages without mixing invocation identities or grants.

The library declares four private Services with separate process names. Processes start on demand. Each package is assigned to the least-loaded slot and stays there for the activation. Several packages can share a process, with independent PluginContexts, resources, settings, grants, and data directories. The slot count limits worker processes only. Normal package shutdown closes its channel; the process exits when the last channel retires. Process crashes, protocol failures, and unresponsive calls terminate every activation sharing that process. All affected packages report `WorkerExited`; the host remains alive. Binder death does not provide a portable exit code or signal, so those diagnostic fields can be absent on Android.

Cancellation revokes the call's grants and delivers a cooperative `std::stop_token` to the plugin. If the plugin unwinds within the five-second grace period, the shared Android worker process stays alive without disturbing sibling packages. An unresponsive call that exceeds the grace period terminates that worker process. A package upgrade drains that package and loads its new version from a separate installed path. Other packages can retain the worker. Replacing an already loaded in-process module requires a host process restart. Uninstall retains data unless the host explicitly requests deletion.

The app owns source selection and imports provider-backed files or directories to a local path. PluginKit reads the ZIP bundle and extracts the applicable target. Inspect the package, obtain approval for the snapshot and services, then await `InstallPackage()`. The installed host APK does not need to contain plugin code. HuxerUI resource directories and settings use the same APIs as desktop packages.

Android builds require API 23 or later and a matching NDK and SDK ABI. Publishing an Android plugin SDK uses the [native `hpk`](#use-the-prebuilt-host-tool) with NDK compiler options. The `hpk abi` step is required even with `HPK_BUILD_GENERATOR=OFF`.

## iOS App Extensions

iOS 26 uses the static HuxerUI SDK and Xcode 26 or newer. The provider signs an independently installed app containing an ExtensionKit `.appex`. Link the plugin implementation into that extension and keep the v1 exports and manifest. Use `ios-arm64` for the manifest target and `worker_process` for its execution mode. The system installs and updates the containing app.

Declare an extension point in the host with `AppExtensionPoint.Definition` and start `IOSPluginHost` from the host's Swift shell. Bind the provider's extension to the host bundle identifier and extension point name. Add the local Swift package at `platform/ios/PluginKit` to the host and extension targets. The extension supplies `IOSPluginExtension.configuration` with a native function that calls `hpk_ios_configure_extension_v1` with its `pluginkit_query_v1` export. Enable `EX_ENABLE_EXTENSION_POINT_GENERATION` on both Xcode targets.

Construct the manager with `RuntimeDesc::IOS()`. Use the system extension browser to enable an installed extension, then choose it from `ListSystemExtensions()`. The iOS versions of `InspectPackage()`, `InstallPackage()`, and `UpgradePackage()` accept that candidate. The verifier gets the system identity in `system_extension` and a digest of the release description reported by the extension. Use the system identity for an allowlist. Runtime calls, service grants, and remote Views use the v1 contracts.

`SetEnabled()` and `UninstallPackage()` manage the host's registration. The extension's writable data lives in the provider's container. Uninstalling with `PluginDataPolicy::Delete` clears the host's saved settings and allocates a fresh data directory on reinstall. The provider controls cleanup inside its own container.

The Swift bridge opens an XPC session and hands off a single connected socket for the multiplexed v1 protocol (RPCs, callbacks, streams, and subscriptions), plus on-demand sockets for RemoteRender. Plugin resources are read from the extension's own bundle. Inspection can cache the compiled resources needed for the host settings UI, with the release description and resource snapshot bounded by the v1 payload limit.

## Install and call from the host

Create one `PluginManager` per writable profile on the owning HuxerUI application thread. Supply `RuntimeDesc::Executable(worker_executable)` on desktop, `RuntimeDesc::Android()` on Android, or `RuntimeDesc::IOS()` on iOS. Use `std::nullopt` for in-process-only desktop or Android hosts. On each startup, register the extension points, host services and any package verifier. [Synchronize bundled plugins](#synchronize-bundled-plugins) if the host ships them, then await `ApplyPendingChanges()` before creating extensions. Each result reports any error applying a staged upgrade.

```cpp
#include "text_formatter.host.h"
#include <huxerui/task.h>
#include <iostream>
#include <utility>

using namespace huxerui;
namespace hpk = pluginkit;

Task<void> InitializePlugins(hpk::PluginManager& plugins) {
  plugins.RegisterExtensionPoint(formatter_sdk::Formatters);
  for (const auto& change : co_await plugins.ApplyPendingChanges()) {
    if (change.error) std::cerr << change.plugin_id << " " << change.message << '\n';
  }
}

Task<std::string> FormatText(hpk::PluginManager& plugins, std::string text) {
  auto formatter = plugins.CreateExtension(formatter_sdk::Formatters, "example.ascii-formatter");
  std::clog << formatter->Name() << '\n';
  formatter_sdk::FormatRequest request{std::move(text)};
  co_return co_await formatter->Format(std::move(request));
}
```

In a running HuxerUI application, construct the manager with the application task scope.

```cpp
hpk::PluginManager plugins(profile_directory, hpk::RuntimeDesc::Executable(worker_executable), UseApplicationTaskScope());
co_await InitializePlugins(plugins);
```

Pass a local `File` for either a directory or a bundle. Inspect it before asking the user to approve the exact snapshot, execution mode, and service grants.

```cpp
const auto inspected = co_await plugins.InspectPackage(package_file);
// Present inspected.package, inspected.target, and the approval digests to the user.
if (inspected.approval) {
    co_await plugins.InstallPackage(package_file, *inspected.approval, {
        .mode = hpk::ExecutionMode::WorkerProcess,
        .services = {},
    });
    auto formatted = co_await FormatText(plugins, "Hello");
}
```

A directory approval binds the payload digest. A bundle approval also binds the SHA-256 of the final ZIP bytes. Source changes require another inspection and approval. The profile installs the selected payload with its resources and uses the payload digest for later lifecycle operations.

### Synchronize bundled plugins

Call this after registering points, services and a verifier, before applying pending upgrades or creating handles. Pass the [staged plugin root](#ship-a-plugin-with-a-desktop-app) from the application installation. Use a directory whose contents the host trusts to execute with the selected privileges. Keep user downloads separate.

```cpp
Task<void> SyncBuiltins(hpk::PluginManager& plugins, File root) {
  hpk::BundledOptions options;
  options.modes = {hpk::ExecutionMode::InProcess, hpk::ExecutionMode::WorkerProcess};
  for (const auto& item : co_await plugins.SyncBundledPackages(root, options)) {
    if (item.error) std::cerr << item.plugin_id << " " << item.message << '\n';
    if (item.status == hpk::BundledStatus::RestartRequired) {
      std::clog << item.plugin_id << " needs a fresh host process\n";
    }
  }
}
```

The default policy allows only worker execution. The example also approves in-process execution and prefers it when the package, host and ABI agree. Selection happens before loading code. Activation failures never trigger fallback. Directory sync considers immediate `<id>/plugin.json` packages in ID order. It runs the configured verifier, reports failures per package, and grants no host services. Directory enumeration failure aborts the scan.

For a ZIP, a custom layout, or specific grants, inspect the source and call `co_await plugins.SyncBundledPackage(source, approval, options)` with the returned `PackageApproval` and a complete `InstallOptions`. Choose one synchronization policy per ID. A later directory sync replaces any explicit grants with an empty list.

Both paths install private snapshots and preserve enablement, the data directory and compatible settings across digest changes, including same-version rebuilds. Synchronization commits before lazy activation. It never probes factories or runs data migrations. A failure on first activation leaves the new snapshot selected. Synchronize again on the next launch for `RestartRequired`. A live worker or outstanding handles can produce `Busy`.

Use `PluginInfo::origin` to hide uninstall controls for `PluginOrigin::Bundled`. Ordinary install, upgrade and uninstall reject a host-managed ID with `BundledPlugin`. Sync rejects an existing user installation with `AlreadyInstalled`, including entries in older profiles without an origin field. Omission from a scan preserves the installation. To retire a shipped ID, remove it from the distribution and call `RemoveBundledPackage(id, digest)` to keep its data and overrides. A later sync that includes the same ID can reinstall it.

In a windowless test, run the same code on the active `testing::UiTest` application scope. Both sides must share the same live HuxerUI Runtime and C++ ABI. See the [CSV UiTest](examples/csv_import/bundled_test.cpp).

### Verify package trust

Hosts that check publisher signatures or maintain an allowlist can register one policy with `SetPackageVerifier()`. Use the application's verifier in place of `VerifyPublisher` in this example.

```cpp
plugins.SetPackageVerifier([](const hpk::PackageVerificationSource& source) {
    return VerifyPublisher(source.package, source.directory, source.bundle);
});
```

`directory` is a read-only snapshot of the selected payload. `bundle` is the exact local ZIP snapshot for bundle sources. The callback runs on a background thread and can overlap with other calls. Use the paths only during the callback. Return a decision and an optional message for the host UI. A rejected inspection returns its decision without an approval. Installation and both kinds of upgrade run the verifier again and report rejection as `PackageRejected`.

The publisher owns signing, signature filenames, and where verification data is stored. For example, a publisher can sign the exact `bundle.json` bytes after bundling and add the signature as a separate ZIP entry. The host reads and validates it using its own policy. PluginKit checks the selected payload against the index. Approve the bundle after any publisher changes because the approval covers the final ZIP bytes.

The profile stores the approved package, grants, enablement, and settings. Open the same profile on subsequent launches to reuse them. Use `ExecutionMode::InProcess` to approve the formatter for in-process use. The `FormatText` call is the same in both modes.

| API | When to use it |
| --- | --- |
| `ListPlugins()` | Inspect installed packages, enablement, mode, worker PID, and staged upgrades. |
| `ListExtensions(point)` | Discover available factories and inspect their `metadata_json`. |
| `CreateExtension(point, candidate)` | Select a specific factory from a discovered `ExtensionInfo`. Refresh candidates after a package upgrade. |
| `CreateExtension(point, plugin_id)` | Select the sole factory for that plugin at the point. Several matching factories report `Ambiguous`. |
| `CreateExtensions(point, plugin_id)` | Create handles for all factories at the point, optionally filtered by plugin ID. |

Creation returns synchronously. An `HPK_REMOTE` handle activates the package on its first managed call. An unmarked in-process interface acquires the native object during creation. The move-only handle releases the instance on destruction. Keep the handle alive through the last call. Release handles that borrow native interfaces before awaiting disable, uninstall, or `Shutdown()`. Await `Shutdown()` before closing the HuxerUI application task scope.

## Worker interface types

Use public pure virtual methods with distinct names and a public virtual destructor on an `HPK_REMOTE` interface. Methods may be `const` and must allow exceptions to propagate. Methods can take zero or more typed parameters in C++ declaration order. A call can interleave several ordinary values, streams, and callback objects.

| Usage | Supported signature |
| --- | --- |
| Ordinary value | `bool`, fixed-width integers (`std::int8_t`–`std::uint64_t`), `float`, `double`, UTF-8 `std::string`, `huxerui::Bytes`, `std::monostate`, scoped `enum class` with fixed-width integer underlying type (at namespace or public record scope), and aliases of these types |
| Containers & variants | `std::vector<T>`, `std::optional<T>`, `std::array<T, N>` (including `std::array<std::byte, N>`), `std::pair<A, B>`, `std::tuple<Ts...>`, `std::map<K, V>`, `std::unordered_map<K, V>`, and `std::variant<Ts...>` with standard comparators/allocators |
| Records | Named non-abstract aggregate structs (at namespace or public record scope) with named public fields; non-virtual helper methods, `operator==`/`<=>`, `static constexpr` members, type aliases, and nested `struct`/`enum class` declarations are allowed |
| Custom value | An owning type with a visible `WireCodec<T>` specialization that projects it to a supported wire value |
| Synchronous method | Return a wire value or `void`. Pass ordinary values by value, `const T&`, `std::string_view`, or `std::span<const std::byte>`. Pass `InputStream`, `OutputStream`, and optional `std::stop_token` (on extension interfaces) by value. Mark a class or synchronous method with `HPK_CONCURRENT` for concurrent background-thread execution. |
| Task method | Return `Task<T>` or `Task<void>`. Pass values, `AsyncInputStream`, `AsyncOutputStream`, and invocation callback objects by value. Mark a class or `Task` method with `HPK_CONCURRENT` to allow same-handle concurrency. |
| Extension view | Return `View` by value from a synchronous extension method. Pass ordinary values (including `const T&`, `std::string_view`, `std::span<const std::byte>`), callback objects, `AsyncInputStream`, and `AsyncOutputStream`. |
| Headless subscription | Return `Task<Subscription<T>>` (default `T = void`) from an extension method. Pass ordinary values, callback objects, `AsyncInputStream`, and `AsyncOutputStream`. |

Aggregate records must not declare base classes, virtual methods, user-declared constructors, private non-static data members, or bit fields; recursive records are rejected. Keep raw pointers, reference results, mutable references, and overloaded or templated virtual methods on in-process-only interfaces.

Link the host and every plugin implementing a `View` contract to `HuxerUI::RemoteRender` from the same checkout. Call the method through the extension handle and put the returned `View` in the host layout. Give a worker view a bounded layout area. Keep the extension handle alive while its view is mounted, and remove an in-process view before stopping or uninstalling its package.

A worker view opens a render connection on mount. Its callbacks, approved host services, and streams share the package's multiplexed PluginKit channel as a retained scope. Unmounting cancels the view's composition tasks and revokes its grants. Use `UseTaskScope()` inside a view to load content asynchronously or report committed changes to the host.

For headless background engines (such as language servers, build/device monitors, or debuggers), return `Task<Subscription<T>>` (`T = void` by default, or any wire handshake value). Inside the plugin, construct the subscription with `Subscription<T>::Start(...)` or `Subscription<T>::Create(...)`, which receives a copyable, thread-safe `SubscriptionContext`:
- `ctx.Post(fn)` marshals background-thread notifications onto the plugin's application thread.
- `ctx.Launch(task_or_factory)` runs managed coroutines under the subscription scope, where `GetService<T>()`, granted receivers/streams, and `GetInvocationStopToken()` remain valid.
- `ctx.RunWorker(work)` runs blocking background work linked to the subscription's stop token and teardown drain.
- `ctx.End(optional_error)` closes the subscription from the plugin side and notifies the host's `sub.OnClosed(...)`.

```cpp
// Plugin side: 1-RTT handshake + background thread pushing through ctx.Post -> ctx.Launch
Task<hpk::Subscription<HandshakeInfo>> EngineImpl::Subscribe(
    std::string root, std::shared_ptr<EngineClient> client) {
  HandshakeInfo info{"engine-v1", root};
  co_return hpk::Subscription<HandshakeInfo>::Create(
      std::move(info), [client = std::move(client)](hpk::SubscriptionContext ctx) -> std::function<void()> {
        auto worker = std::make_shared<std::jthread>([ctx, client](std::stop_token) {
          while (!ctx.StopToken().stop_requested()) {
            auto event = WaitNextEvent(ctx.StopToken());
            ctx.Post([ctx, client, event = std::move(event)]() mutable {
              (void)ctx.Launch([client, event = std::move(event)]() -> Task<void> {
                co_await client->OnEvent(std::move(event));
              });
            });
          }
        });
        return [worker] { worker->request_stop(); if (worker->joinable()) worker->join(); };
      });
}

// Host side: open, inspect handshake, and close cleanly
auto sub = co_await engine->Subscribe("/repo", client);
std::clog << sub.Value().engine_name << '\n';
sub.OnClosed([](std::optional<hpk::Error> err) { /* handle clean End() or failure */ });
co_await sub.CloseAsync();
```

Each retained scope (`View` or `Subscription`) is bounded to 4 concurrent reverse callbacks so one noisy subscription cannot starve sibling scopes or mounted views. Closing the `Subscription`, dropping its `ExtensionHandle`, disabling the package, or shutting down immediately revokes grants and drains background work before instance teardown.

In-process views inherit the host's theme. Worker views inherit the worker application's theme. Set an explicit theme inside the plugin view when it needs particular styles in both modes.

Declare custom mappings in the interface header or in a header it includes. A mapping defines `WireType`, `static WireType Encode(const T&)`, and `static T Decode(WireType)`. Explicit `WireCodec<T>` specializations take precedence over built-in codecs and are useful for application values that need custom validation or canonicalization. The CSV SDK maps a validated separator to text, for example.

```cpp
using namespace huxerui;

template<>
struct pluginkit::WireCodec<csv_import::Separator> {
  using WireType = std::string;

  static WireType Encode(const csv_import::Separator& value) { return value.Text(); }
  static csv_import::Separator Decode(WireType text) {
    return csv_import::Separator(std::move(text));
  }
};
```

IPC encodes the wire representation as CBOR. In-process dispatch uses the original C++ type. The contract fingerprint includes method signatures, parameter names and order, and the selected wire representations. Both the host and plugin must build with the published bindings. Ordinary IPC requests and replies have an 8 MiB limit. Use streams for large inputs or outputs. [CSV exporter contract](examples/preview/sdk/exporters/export_contract.h)

### Streams, concurrency, and cancellation

Move SDK streams from the host into the extension call. In process the plugin reads from or writes to the original endpoint. A worker routes stream operations to their original endpoints in chunks of up to 1 MiB. Complete each operation before starting the next one. Synchronous worker stream callbacks run on a host I/O thread. Supply endpoints that can run there independently of the waiting application thread. Asynchronous stream callbacks run in the manager's application task scope.

The plugin must successfully call `Close()` or await `CloseAsync()` on each output before returning success. The host can stage an output file and publish it after the call succeeds. Stream and callback access ends with that invocation (or retained scope), and cancellation or worker exit revokes outstanding grants. Await operations within the invocation or an awaited child Task. [CSV stream implementations](examples/csv_import/plugin/csv_package.h)

Calls across distinct `ExtensionHandle` instances run concurrently by default over the package's multiplexed transport (up to 64 concurrent in-flight calls per worker). Calls on the same `ExtensionHandle` are serialized by default; mark an interface class or method (Task or synchronous) with `HPK_CONCURRENT` to allow concurrent execution on the same handle in both `InProcess` and `WorkerProcess` modes. The default deadline is 5 seconds, including startup and queue time. Pass a different timeout to `CreateExtension()` or `CreateExtensions()` if the workload needs it.

Synchronous methods behave according to the calling thread:
- On the **host application (UI) thread**, a synchronous call fails fast with `Busy` if the handle is occupied by a conflicting call, and worker-side host service callbacks report `CallbackUnavailable` to prevent UI-thread deadlock.
- On a **non-application background thread**, synchronous calls queue cleanly on serialized handles, run concurrently across threads when marked `HPK_CONCURRENT`, support cooperative cancellation via an optional `std::stop_token` parameter, and can invoke synchronous host services in both `InProcess` and `WorkerProcess` modes (host service implementations always run on the host application thread).
- Background C++ threads can also bridge any `Task<T>` call synchronously with `plugins.SyncWait(task, stop)` or `SyncWait(app_scope, task, stop)` (calling `SyncWait` on the application thread fails fast with `ReentrantCall`).

```cpp
// Background C++ thread: call HPK_CONCURRENT sync methods directly or bridge Task<T> with SyncWait
std::jthread worker([&plugins, &engine](std::stop_token stop) {
  auto parsed = engine->ParseSync("int x = 1;", {}, stop);           // concurrent sync + cooperative stop
  auto hover = plugins.SyncWait(engine->HoverAsync("x"), stop);      // bridge async Task<T> safely
});
```

Cancelling a managed Task or cancelling a synchronous call's `std::stop_token` requests cooperative stop in both `InProcess` and `WorkerProcess` modes. Plugin code can inspect `GetInvocationStopToken()`, accept `std::stop_token`, or run blocking work with `RunInvocationWorker()`, which tracks background leases until exit. When a cooperative worker unwinds within the 5-second cancellation grace period, the worker process stays alive without restarting; if a worker ignores cancellation past the grace period, PluginKit aborts and retires that generation. A call that times out in the queue leaves running calls alone. An unexpected worker exit completes pending calls with `WorkerExited`. A later call through a new handle starts a fresh activation.

### Host services and invocation callbacks

For reusable host functionality, mark a service interface with `HPK_REMOTE` and publish its generated bindings in the host SDK. Its `Task` operations accept ordinary values as well as `AsyncInputStream` and `AsyncOutputStream`. Register one implementation with `ProvideService<T>()` before calling `ApplyPendingChanges()` or installing packages that require it. Add the service's contract ID to `InstallOptions::services` or `UpgradeApproval::services` when approving the package.

```cpp
plugins.ProvideService<csv_import::ImportStatus>(status_implementation);

hpk::InstallOptions options{
    .mode = hpk::ExecutionMode::WorkerProcess,
    .services = {std::string(hpk::Contract<csv_import::ImportStatus>::Info.id)},
};
co_await plugins.InstallPackage(package_file, *inspected.approval, std::move(options));
```

Within a managed plugin call, `GetService<T>()` returns a handle synchronously. The method call checks the current invocation and the package's grant. Task service methods work in both execution modes (in calls, mounted views, and subscriptions). Synchronous service methods work in synchronous managed in-process calls and in synchronous worker calls invoked from non-application host threads (returning `CallbackUnavailable` if the host application thread is blocked waiting on the worker). An SDK can wrap a service in an ordinary function so the plugin calls `co_await SetImportedRows(rows)`. [CSV service interface](examples/preview/sdk/services/import_status.h), [CSV SDK helper](examples/preview/sdk/csv_sdk.h)

For progress or other data specific to one call, pass a `std::shared_ptr<T>` to a Task operation. Declare `T` as an `HPK_REMOTE` interface in a separate SDK header with Task methods that take ordinary values. The SDK build generates the callback binding beside that header, such as `receivers/import_progress.bindings.h`. The host supplies a concrete implementation. The plugin uses `co_await progress->OnRows(rows, input_bytes)`. A null pointer omits the callback. Several callback parameters can refer to different host objects. [CSV callback interface](examples/preview/sdk/receivers/import_progress.h), [CSV importer](examples/csv_import/plugin/csv_importer.cpp)

Host Task service, receiver callback, and marshaled synchronous host service implementations all run on the manager's application thread/scope. They may read snapshots such as `ListPlugins()`, `ListExtensions()`, and `GetSettings()`. Schedule management changes and further managed calls after the callback returns to avoid `ReentrantCall`.

## Resources and settings

`PluginContext::Info()` provides the plugin ID, release version, and approved digest. `BundleDirectory()` points to the installed snapshot, which plugin code should treat as read-only. `DataDirectory()` points to the writable data directory selected by the current profile. Both paths are HuxerUI `File` values.

For plugin resources, add `RESOURCE_ROOT resources RESOURCE_NAMESPACE ascii_strings` to `hpk_add_plugin()`. The helper uses HuxerUI to compile the resource directory and stages the complete compiled output as `resources/`. The plugin can use the generated keys with `context.Resources().GetString(...)`, `GetRawResource(...)`, or the image getters. PluginKit opens one resource resolver for the activation and retains it through `OnDeactivate`. [CSV resource build](examples/csv_import/plugin/CMakeLists.txt)

### Show package details and icons

Add any of these optional top-level fields to `plugin.json`. The host can show them before installation and while the plugin is disabled. Keep each extension's `metadata` for information specific to its extension point.

```json
{
  "name": "ASCII Formatter",
  "description": {"resource": "ascii_strings:strings/description"},
  "icon": {"resource": "ascii_strings:images/formatter"}
}
```

`name` and `description` accept literal text or a string resource. Put the default description in `resources/strings/common.properties` and a translation in `resources/strings-zh/common.properties`. Put the icon in `resources/images/formatter.svg` or supply raster variants such as `formatter.png` and `formatter@2x.png`. Use the logical key without the extension or scale suffix. The name falls back to the package ID. Missing descriptions and icons stay empty.

Capture the effective configuration in the host UI and pass it into the query. The default is the SDK's default locale and 1× scale.

```cpp
const auto configuration = UseService<Resources>()->Configuration();

// Before installation, use a directory, a bundle, or an iOS system candidate.
const auto inspected = co_await plugins.InspectPackage(source, configuration);
if (inspected.display) {
    const auto& preview = *inspected.display;
    std::clog << preview.name << " (" << inspected.package.id << ")\n";
}

// For an installed plugin, use the ID returned by ListPlugins().
const auto display = co_await plugins.GetPackageDisplayInfo(plugin_id, configuration);
```

In the host View, use `Text(display.name)` and, when present, `Image(*display.icon).Fit(ImageFit::Contain)`. The returned `PackageDisplayInfo` owns its strings and resolved raster or vector asset, so it survives staging cleanup, upgrades and removal. Refresh it when the selected digest, locale or display scale changes. The installed query verifies the current snapshot on a background thread without activating the plugin. Pending upgrades become visible at commit.

`PackageInfo` retains the original `ManifestText` and `ImageResource` declarations. A verifier rejection leaves both `display` and `approval` empty. Show the verified identity and approval details alongside author-supplied branding. Changing the preview configuration does not change the approval.

Names must be nonblank single-line text up to 256 UTF-8 bytes. Descriptions allow up to 4096 UTF-8 bytes. Raster icons are limited to 4 MiB encoded and 2048 pixels per side. Compiled SVG icons allow up to 2048 logical units per side. HuxerUI checks raster metadata during lookup and decodes pixels later. On iOS, a reference in either display fields or settings includes the compiled resource directory in the extension release description. The entire message must fit the 8 MiB limit, with at most 4096 resource files.

### Declare settings and defaults

Put optional settings in the top-level `settings` array in `plugin.json`. Each item needs a stable `key` using the same identifier syntax as a plugin ID, a `type`, a user-facing `title`, and a `default` that satisfies that setting's type and constraints. `description` is optional. The array order gives the host the display order.

| Manifest type | Suggested host control | Value and constraints |
| --- | --- | --- |
| `boolean` | Toggle or checkbox | JSON boolean |
| `integer` | Integer field | Signed 64-bit integer with optional inclusive `minimum` and `maximum` |
| `string` | Text field | UTF-8 string |
| `enum` | Dropdown | String chosen from the ordered `options` array. Each option has a unique `value` and a `title`. The required default matches one of those values. |

The formatter above initially selects `Preserve`. A saved `"letter_case": "upper"` selects `Uppercase`. The host saves the stable option value and displays the option title.

### Localize the form

Titles, descriptions, and option titles accept plain strings or a string resource reference. For example, replace the formatter's title value with this object.

```json
{"resource": "ascii_strings:strings/letter_case"}
```

Add `letter_case = Letter case` to `resources/strings/common.properties` and `letter_case = 字母大小写` to `resources/strings-zh/common.properties`, then build and package the resources. Inspection, installation, and upgrades validate references using the SDK's default configuration. The host calls `GetSettings(plugin_id, locale)` with the current UI locale to resolve the labels. HuxerUI supplies the fallback text when a translation is missing. Refresh the snapshot when the UI locale changes. Disabled plugins also expose their schema and text.

### Read, save, and apply values

`GetSettings()` returns the localized `schema`, the `effective` values to display, explicit `overrides`, the saved `revision`, and the `active_revision` when the plugin is active. Read labels with `std::get<std::string>(field.title)`. Use the field type and constraints to choose an editor. For an enum, select the option whose `value` equals the effective value.

```cpp
const auto locale = Locale::FromLanguageTag("zh-Hans-CN");
auto settings = plugins.GetSettings("example.ascii-formatter", locale);
auto overrides = std::move(settings.overrides);
overrides.insert_or_assign("letter_case", std::string{"upper"});
co_await plugins.SetSettingsAsync("example.ascii-formatter", settings.revision, std::move(overrides));
```

Save the complete override map. Remove a key to restore its default. A stale edit reports `SettingsChanged`. `SettingsValidationError::Issues()` gives the keys and reasons for a rejected edit. A successful change persists the values atomically and publishes a `PluginCatalogChange::SettingsChanged` event.

The plugin reads effective values with `PluginContext::Settings()`, including defaults. All instances share the snapshot captured at activation. A saved edit applies on the next activation in either execution mode. Use the saved and active revisions to show whether an edit has taken effect. To apply it immediately to an enabled package, disable and re-enable the plugin and obtain new handles.

## Manage the package lifecycle

| Operation | Behavior |
| --- | --- |
| `SetEnabled(id, enabled)` | Persists enablement for the whole package. Disabling closes existing handles and retires the active generation. |
| `UpgradePackage(source, approval)` | Pass the installed digest, the replacement's `PackageApproval`, and the full service grant list. Local package upgrades accept a different digest at the same version. Worker and unloaded in-process plugins can update immediately. Replacing a module already selected in this process returns `RestartRequired`. Call `ApplyPendingChanges()` in a new host process. |
| `UninstallPackage(id, digest)` | Removes the catalog entry, grants, and package. The default keeps data and saved settings for a later installation. Pass `PluginDataPolicy::Delete` to delete them. `CleanupPending` means the profile committed and a later opening will retry file cleanup. |

For a restart upgrade, PluginKit retains the approved ZIP until the new host process can apply the current verifier policy to it. An enabled upgrade validates the new activation and all factories on a copy of plugin data. Perform any plugin data migration in `OnActivate` and make it safe to run on later activations. The commit selects the package, grants, data, and settings together. If validation fails or is interrupted, the profile reopens the previous committed release. An in-process validation failure after mapping the candidate can require another host restart to load that release. After a successful upgrade, refresh candidates and create new handles.

Upgrades and reinstalls keep explicit settings whose keys and types still match and whose values pass the new constraints. Other settings take their new defaults. A disabled package stays disabled through upgrade.

### Observe changes and diagnose failures

Call `ListPlugins()` for the initial catalog and retain the move-only token from `SubscribeEvents()` for future changes. Events arrive on the manager's application task scope after the corresponding state update. They include catalog changes, activation and stop events, worker exits, and upgrade failures. Destroying the token stops future deliveries.

`Diagnostics(plugin_id)` returns the installed status, current runtime state, and latest failure for the manager session. Use `Error::Code()` and `ErrorName()` for error handling. For `ContractMismatch`, check that your manifest points match the exported factories and that the host and plugin were built with the same published SDK and ABI. For `ApprovalMismatch`, inspect the current package files and present their digest for approval again. [Host API reference](include/huxerui/pluginkit.h)

## Build the example preview

Photo Studio and the CSV command mode share the same preview app. Keep a checkout of Lib-RemoteRender beside Lib-PluginKit, or set the `REMOTE_RENDER_SOURCE` CMake cache variable in the preview and Photo Studio plugin builds. From `examples/preview`, run the build command for your target.

| Target | Build command | Preview output |
| --- | --- | --- |
| Windows | `huxerui build windows --abi x86_64 --config release` | `example_lib_plugin_kit.exe` |
| macOS | `huxerui build macos --abi arm64 --config release` | `example_lib_plugin_kit.app/Contents/MacOS/example_lib_plugin_kit` |
| Linux | `huxerui build linux --abi x86_64 --config release` | `example_lib_plugin_kit` |
| Android | `huxerui build android --abi arm64-v8a --config debug` | `app-debug.apk` |
| iOS | `huxerui build ios` | `Lib-PluginKit Preview.app` |

On desktop the preview publishes its plugin SDK in `sdk/` under the build directory printed by the CLI. On Android, use `platform/android/app/.cxx/Debug/<configuration-hash>/<abi>/sdk` and `platform/android/app/build/outputs/apk/debug/app-debug.apk`, relative to `examples/preview`.

Build standalone example plugins with the same SDK, ABI, toolchain, and configuration as the preview. For Intel macOS, substitute `--abi x86_64`. Set `CMAKE_OSX_ARCHITECTURES` to the chosen ABI for standalone macOS plugin builds and match the preview's deployment target, which defaults to macOS 12.0. For Linux aarch64, select `--abi aarch64` and use a matching SDK and compiler. For Android, use the matching NDK and the [Android CMake options](examples/csv_import/README.md#verify-on-android).

## Run Photo Studio

Build the two effect packages from the repository root using the [preview SDK](#build-the-example-preview).

```sh
cmake -S examples/photo_filters/plugin -B build/photo-plugins -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DPHOTO_STUDIO_SDK="<absolute path to preview build>/sdk"
cmake --build build/photo-plugins
```

For an Android debug build, set `CMAKE_BUILD_TYPE=Debug` and pass the matching Android plugin SDK as `PHOTO_STUDIO_SDK`. On macOS, sign each package library before approving its digest.

Launch the preview executable with no arguments, or open the preview APK on Android. **Install folder** accepts `build/photo-plugins/packages/warm/Release` or `build/photo-plugins/packages/mono/Release`. Select the `Debug` folder for a debug build. **Install bundle** accepts a file produced by `hpk bundle`. **Open photo** accepts a JPEG or PNG. The studio starts with a sample photo.

Choose **Run in worker** or **Run in app** for Warm Tone to try the same plugin view in either mode. Its slider and presets set the strength. **Apply** streams the result pixels back to the host and updates the color swatches using the returned palette. **Soft · 35%** exercises a retained callback object, and **Golden · 80%** exercises an approved host service. **Remove effect** unmounts the view and releases its use of the extension handle. Black & White uses the studio's own strength slider. [Host UI](examples/preview/src/photo_studio.cpp) · [Filter contract](examples/preview/sdk/photo/image_filter.h) · [View contract](examples/preview/sdk/photo/effect_panel.h)

The sample is [Mountain Lake Sunset](https://commons.wikimedia.org/wiki/File:Mountain_Lake_Sunset.jpg) by 420 Photography, dedicated to the public domain under CC0 1.0.

### Run Photo Studio on iOS

Set the development team in `examples/preview/platform/ios/Config/Local.xcconfig` and run `huxerui build ios` from `examples/preview` to generate the Xcode library integration and build the preview. Install the preview on an iOS 26 device. Use `HPK_LLVM_ROOT` or `HPK_HOST_TOOL` when the native SDK generator needs an explicit toolchain. The Xcode build log prints the published Photo Studio plugin SDK path.

Open `examples/photo_filters/plugin/platform/ios/WarmToneProvider.xcodeproj`. Copy the example local configuration and set the provider's development team, `HUXERUI_HOME`, and `PHOTO_STUDIO_SDK` to the path published above. Build and install the **WarmToneProvider** scheme on the same device. If you change the Photo Studio bundle ID for signing, match it in the provider's `AppExtensionPoint.Identifier`.

In Photo Studio, open **Manage extensions**, enable **Warm Tone**, then select **Refresh extensions** and approve the effect. Try **Soft · 35%**, **Golden · 80%**, and **Apply** to exercise the remote View, receiver, host service, and image streams. Disable the extension in the system browser and refresh to test removal from the view. **Remove effect** removes the host's approval and registration. [Warm Tone extension entry](examples/photo_filters/plugin/platform/ios/Extension/WarmToneExtension.swift)

## Run the CSV example

The CSV plugin package provides two importers and one exporter. It exercises progress callbacks, host services, localized settings, and synchronous and asynchronous streams. The [CSV example guide](examples/csv_import/README.md) shows how to install it from the command line and run the desktop and Android regressions against the same preview build.

## License

Lib-PluginKit uses the [MIT License](LICENSE). See the [design document](docs/design.md) for architecture and planned capabilities, and [skills/huxerui-pluginkit](skills/huxerui-pluginkit/SKILL.md) for an AI agent skill covering contract authoring, host/plugin integration, and packaging.

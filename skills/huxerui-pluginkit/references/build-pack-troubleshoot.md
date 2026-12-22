# Build, Packaging & Troubleshooting Reference

## Host CMake Setup

Use a shared HuxerUI SDK on desktop (`find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared)`):

```cmake
huxerui_use_library(my_host TARGET HuxerUI::PluginKit PATH "${PLUGINKIT_SOURCE}")

# Scans headers for HPK_REMOTE, generates *.bindings.h, *.host.h, *.contract.json,
# and publishes a self-contained SDK under plugin-sdk/my_host/<Config> (or OUTPUT_DIRECTORY).
hpk_add_sdk(my_host
    HEADERS sdk/engine.h sdk/client.h sdk/services
    BASE_DIRECTORY sdk
)
# Stages hpk-worker beside the host executable and wires runtime packaging.
hpk_use_worker(my_host)
```

- Include `<huxerui/pluginkit.h>` and generated `*.host.h` headers in host sources.
- Include every referenced Receiver header in `HEADERS` so `hpk gen` can resolve its published path.
- If a contract returns `huxerui::View`, link both host and plugin against `HuxerUI::RemoteRender` from the same checkout.

## Standalone Plugin CMake Setup & Manifest

```cmake
cmake_minimum_required(VERSION 3.24)
project(MyEnginePlugin LANGUAGES CXX)

set(HUXERUI_HOME "$ENV{HUXERUI_HOME}" CACHE PATH "HuxerUI SDK directory")
if (ANDROID)
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS static HINTS "${HUXERUI_HOME}" NO_CMAKE_FIND_ROOT_PATH)
else ()
    find_package(HuxerUI CONFIG REQUIRED COMPONENTS shared HINTS "${HUXERUI_HOME}")
endif ()

set(MY_HOST_SDK "$ENV{MY_HOST_SDK}" CACHE PATH "Published host plugin SDK")
include("${MY_HOST_SDK}/PluginKit.cmake")

add_library(my_engine SHARED engine_plugin.cpp)
hpk_add_plugin(my_engine MANIFEST plugin.json.in)
```

`plugin.json.in`:
```json
{
  "schema_version": 1,
  "id": "org.example.my-engine",
  "version": "1.0.0",
  "target": "@package_target@",
  "execution_modes": ["in_process", "worker_process"],
  "cpp_abi": "@cpp_abi@",
  "extensions": [
    {
      "point": "ide.language-engine",
      "metadata": {"languages": ["cpp"]}
    }
  ]
}
```

Plugin export (`engine_plugin.cpp`):
```cpp
#include "engine.bindings.h"
#include "workspace.bindings.h"
#include <huxerui/pluginkit/plugin.h>

HPK_EXPORT_PLUGIN(OnActivate, OnDeactivate,
    huxerui::pluginkit::BindExtension<my_sdk::Engine, MyEngineImpl>(my_sdk::Engines))
```

- Plugin and point IDs: 1–128 chars, lowercase ASCII `[a-z0-9]`, followed by `[a-z0-9._-]`.
- Factory order per extension point in `plugin.json.in` **must** match the order in `HPK_EXPORT_PLUGIN(...)`.

## CLI & Platform Gotchas

### macOS
1. **LLVM for `hpk gen` / `hpk abi`**: Apple Clang does not ship `clang-c/Index.h` or `libclang.dylib`. Install Homebrew LLVM (`brew install llvm`) and export `HPK_LLVM_ROOT=/opt/homebrew/opt/llvm` (or add its `bin/` to `PATH`) when generating SDKs or building `hpk` from source.
2. **Ad-hoc signing before inspection**: On macOS ARM64, sign the plugin library *before* `InspectPackage()` / `hpk pack` so the approval SHA-256 covers the signed binary:
   ```sh
   codesign --force --sign - build/packages/my_engine/Release/plugin.dylib
   ```

### Multi-Target Packaging
- Build one target package directory with `hpk pack <platform> --abi <abi> --config release --target <cmake_target>` (last stdout line is JSON with `path`, `id`, `version`, `digest`).
- Combine target directories into one `.hpk` ZIP bundle with `hpk bundle <dirs...> --output <name>.hpk`.

### Android & iOS Quick Notes
- **Android**: Call `PluginKit.initializeProcess(this)` in `Application.attachBaseContext()` before loading the host library; set `huxeruiStl=c++_shared`; use `RuntimeDesc::Android()`. Four private Service worker slots are shared across packages (each package gets an isolated multiplexed socket channel and `PluginContext`).
- **iOS**: Uses `RuntimeDesc::IOS()` and ExtensionKit `.appex` (`"target": "ios-arm64"`, `"execution_modes": ["worker_process"]`). Swift `IOSPluginHost` / `IOSPluginExtension` bridge a single multiplexed socket over XPC plus on-demand RemoteRender sockets.

## `ErrorCode` Troubleshooting Matrix

| ErrorCode | Most Likely Cause | Fix |
| --- | --- | --- |
| `ContractMismatch` | Host and plugin built against different SDK revisions, wrong factory order in `plugin.json`, unregistered point, or `cpp_abi`/HuxerUI runtime mismatch in `InProcess`. | Rebuild plugin against the exact published SDK; verify `plugin.json` order matches `HPK_EXPORT_PLUGIN`. |
| `ApprovalMismatch` | Plugin binary or resources changed after `InspectPackage()` (very common on macOS if `codesign` ran *after* inspection). | Sign first, then re-run `InspectPackage()` and pass the new `PackageApproval`. |
| `ServiceDenied` | Plugin called `GetService<S>()` for a contract ID not listed in `InstallOptions::services` (or `UpgradeApproval::services`). | Add `std::string(Contract<S>::Info.id)` to `InstallOptions::services`. |
| `ServiceUnavailable` / `ReceiverClosed` | Plugin called `GetService<S>()` or a receiver outside an active invocation / view / `ctx.Launch()` coroutine (e.g., directly from a raw `std::thread`), or after scope closure. | Marshal background threads via `ctx.Post` -> `ctx.Launch`; check scope lifetime. |
| `CallbackUnavailable` | Called a synchronous `HostService` from a `Task`, or from a synchronous worker call initiated on the host UI thread. | Use a `Task` `HostService` method in coroutines, or invoke sync extension methods from a non-UI background thread. |
| `ReentrantCall` | Host callback (`HostService` / `Receiver`) called back into `PluginManager` or an `ExtensionHandle`, or `SyncWait` was called on the HuxerUI application thread. | Schedule follow-up plugin calls asynchronously after the callback returns; call `SyncWait` only from background threads. |
| `Busy` | Synchronous call on the host UI thread hit an occupied handle; or a retained scope hit its 4 in-flight reverse callbacks quota; or worker hit 64 concurrent calls. | Use `Task` on UI thread, add `HPK_CONCURRENT` where safe, or coalesce rapid subscription notifications. |
| `Io` (on return) | Plugin returned success without calling `Close()` / `CloseAsync()` on every supplied `OutputStream` / `AsyncOutputStream`. | Always close every output stream and check its `IoResult` before returning. |
| `WorkerExited` | Worker crashed, exited unexpectedly, or failed to unwind within 5s of cancellation. | Inspect `Diagnostics(plugin_id)` / `SubscribeEvents()`; ensure long work polls `GetInvocationStopToken()` / `std::stop_token`. |

# Build, packaging and troubleshooting

Check the consuming project's PluginKit revision, C++ ABI, target SDK and build configuration on both sides. The CMake helpers below use CMake 3.24+ and C++20. Desktop builds use the shared HuxerUI SDK. For an existing mcpp project, check `mcpp.toml`, `build.mcpp` and `modules/pluginkit.cppm` for the `huxerui.pluginkit` module and platform sources. CMake helpers belong to `cmake/PluginKit.cmake`.

## Publish the host SDK

In an existing desktop app with the shared SDK selected, use the project's pinned PluginKit dependency or a checkout.

```cmake
huxerui_use_library(viewer TARGET HuxerUI::PluginKit PATH "${PLUGINKIT_SOURCE}")
hpk_add_sdk(viewer HEADERS sdk/engine.h sdk/client.h sdk/services BASE_DIRECTORY sdk)
hpk_use_worker(viewer)
```

- `HEADERS` accepts files and recursive directories. A lone directory is its own publication base. Other inputs default to the current CMake source directory. Choose a common `BASE_DIRECTORY` for stable include paths. Include all dependencies, especially separate receiver headers. Add `CLANG_OPTIONS` for parser includes or defines.
- The `viewer-plugin-sdk` target publishes headers, `*.bindings.h`, `*.host.h`, `*.contract.json`, `PluginKit.cmake` and `cpp-abi.txt` under `plugin-sdk/viewer/<Config>`. Keep `OUTPUT_DIRECTORY` outside the scanned inputs. Distribute the matching SDK for each target and configuration.
- Include `<huxerui/pluginkit/contract.h>` in SDK contracts, `<huxerui/pluginkit.h>` and generated `*.host.h` in host code, and `<huxerui/pluginkit/plugin.h>` and `*.bindings.h` in plugin code. For remote View contracts link both sides to the same revision of `HuxerUI::RemoteRender`.
- `hpk_use_worker` stages the desktop worker and registers packaging rules. An in-process-only desktop host can omit it. See the platform notes for mobile.

### Locate hpk

CMake uses `prebuilt/hpk/<host>/hpk` (`hpk.exe` on Windows) when the source fingerprint matches. Pick the build machine's platform and ABI even when cross-compiling. A missing or stale prebuilt falls back to a source build. Override with `HPK_HOST_TOOL` or force a build with `HPK_USE_PREBUILT_HOST_TOOL=OFF`. Use the executable path explicitly in shell and CI commands.

`hpk gen` and `hpk abi` need LLVM 18+ with Clang, libclang and resource headers. Set `HPK_LLVM_ROOT` to the LLVM prefix or put its `bin` on `PATH`. Source builds also need `clang-c` headers. For macOS use an LLVM installation that includes libclang. For Windows use Clang compatible with the installed MSVC headers.

## Build a standalone plugin

Use the host's published SDK. Select the shared HuxerUI SDK on desktop or the installed static SDK on Android before defining the plugin target.

```cmake
include("${VIEWER_SDK}/PluginKit.cmake")
add_library(my_engine SHARED engine_plugin.cpp)
hpk_add_plugin(my_engine MANIFEST plugin.json.in
    RESOURCE_ROOT resources RESOURCE_NAMESPACE engine_assets)
```

`hpk_add_plugin` augments an existing shared or module target. `SDK` defaults to the directory of the included module. Supply both resource arguments or omit both. Export factories from the plugin implementation, including the generated bindings for the interfaces it uses.

```cpp
HPK_EXPORT_PLUGIN(OnActivate, OnDeactivate,
    hpk::BindExtension<engine_sdk::Engine, EngineImpl>(engine_sdk::Engines))
```

Each hook has signature `void(const hpk::PluginContext&)`. Pass `nullptr` for an omitted hook. Match the order of factories **within each point** to the order in `extensions`. Several implementations can share a point. Contract identities come from SDK bindings.

### Manifest and resources

```json
{
  "schema_version": 1,
  "id": "example.engine",
  "version": "1.0.0",
  "target": "@package_target@",
  "execution_modes": ["in_process", "worker_process"],
  "cpp_abi": "@cpp_abi@",
  "name": "Example Engine",
  "description": {"resource": "engine_assets:strings/description"},
  "icon": {"resource": "engine_assets:images/engine"},
  "extensions": [
    {"point": "example.engines", "metadata": {"languages": ["cpp"]}}
  ],
  "settings": [
    {"key": "detail", "type": "enum", "title": "Detail", "default": "brief",
     "options": [{"value": "brief", "title": "Brief"}, {"value": "full", "title": "Full"}]}
  ]
}
```

- Use stable plugin and point IDs of 1–128 characters matching `[a-z0-9][a-z0-9._-]*`. Advertise only modes supported by the whole package. Use `in_process` alone for unmarked interfaces. Put extension-specific optional JSON objects in `metadata`.
- Optional package `name` and `description` accept literal text or string references (`ManifestText`). The name defaults to the package ID. Use `resources/strings/common.properties` for defaults and e.g. `resources/strings-zh/common.properties` for translations. Supply `resources/images/engine.svg` or raster variants such as `engine.png` and `engine@2x.png`. Use logical image keys without suffixes. Plugin code uses generated keys with `context.Resources()`.
- The optional `settings` array defines display order. Give each entry a stable `key`, `type`, `title` and valid `default`. Use `boolean`, `integer` with optional inclusive `minimum` and `maximum`, `string` or `enum` with unique string option values. The enum default must match a value. Titles, optional descriptions and option titles accept string references. Validate references in the default configuration. See [host display and settings](host-and-packages.md#display-package-details-and-settings).

## Ship plugins with a desktop app

After `hpk_add_sdk(viewer ...)` and before `huxerui_configure_project_app(viewer)`, build in the same tree.

```cmake
add_library(my_engine SHARED plugins/engine_plugin.cpp)
hpk_add_plugin(my_engine SDK_TARGET viewer MANIFEST plugins/plugin.json.in
    RESOURCE_ROOT plugins/resources RESOURCE_NAMESPACE engine_assets)
hpk_bundle_plugin(viewer TARGET my_engine)
```

`SDK_TARGET` selects the SDK producer and resolves its ABI stamp at build time. Keep the plugin ID fixed at configure time. For an existing package directory use `hpk_bundle_plugin(viewer PACKAGE path/to/package)` instead. Windows and Linux stage `plugins/<id>` beside the executable. macOS stages `Contents/PlugIns/<id>` and ad-hoc signs modules lacking a valid signature. `OUTPUT_DIRECTORY` overrides the build-tree root. `HUXERUI_PACKAGE` enables installation in the app layout.

Use the app's signing policy for distribution. Preserve valid publisher signatures. At startup [synchronize the staged packages](host-and-packages.md#synchronize-host-distributed-plugins) before creating handles.

## Package for distribution

`hpk pack` invokes `huxerui build` in a CLI project and selects one package produced by this build. It defaults to Release. Specify the CMake target if the project builds multiple plugins. For plain CMake use `cmake --build build --target my_engine-package` and collect `build/packages/my_engine/<Config>`.

```sh
hpk pack windows --abi x86_64 --target my_engine
hpk bundle artifacts/windows.hpk artifacts/linux artifacts/android.hpk --output dist/engine.hpk
```

Use the last JSON line from `pack` for `path`, `target`, `id`, `version` and `digest`. In CI upload each complete package directory or per-platform ZIP, then run `hpk bundle` once in the publishing job. Inputs can be package directories, parent directories or existing bundles. Require one ID and version and unique platform/ABI targets. All supplied targets are selected by default. Filter with `--platform windows,android` or `--package-target android-arm64-v8a,macos-arm64`. The output suffix is configurable.

The payload digest includes the manifest, library and compiled resource tree. Finish module signing before inspection and bundling. Apply publisher-specific signing of the archive before final approval. Preserve the exact approved bytes.

## Platform integration

- **Desktop.** Windows x86_64 MSVC, macOS arm64/x86_64 and Linux x86_64/aarch64 GNU use one package per ABI. Build in a Visual Studio developer shell on Windows. Install OpenSSL development files on Linux. Check signing and Library Validation on macOS.
- **Android.** Target arm64-v8a or x86_64. Set `huxeruiStl=c++_shared`. Use `hpk_use_worker(app)` or `hpk_use_runtime(app)` for an in-process-only app. Call `PluginKit.initializeProcess(this)` in `Application.attachBaseContext` before loading the host library. Load that library only when the call returns false. Skip host-only initialization in worker processes. The APK supplies the shared runtime and STL. Independently built plugins link the published runtime. Import provider-backed files to a local path first. Four private Service processes can each host multiple packages with separate channels and contexts.
- **iOS 26.** Use the static SDK, Xcode 26+, the local Swift package `platform/ios/PluginKit` and ExtensionKit. A provider app ships a signed `ios-arm64`, `worker_process`-only `.appex`. Declare the system extension point and match the host bundle ID and point name. Wire `IOSPluginHost` and `IOSPluginExtension.configuration` to the v1 export via `hpk_ios_configure_extension_v1`. Enable extension point generation on both targets. Select an enabled candidate through `ListSystemExtensions()`. The system manages installation and updates. Host display and settings references can require the compiled resource directory in the release message, which must fit 8 MiB.

## Diagnose failures

| Symptom | Check first |
| --- | --- |
| `ContractMismatch` | Compare published SDK, registered points, export order, fingerprints, runtime identity and C++ ABI. |
| `ApprovalMismatch` or `PackageRejected` | Reinspect changed bytes or review the verifier decision. Do not bypass verification. |
| `ServiceDenied` or `ServiceUnavailable` | Check registration, approved contract IDs and the current managed scope. |
| `ReceiverClosed`, `CallbackUnavailable` or `ReentrantCall` | Check [callback lifetime and thread](runtime-and-threading.md#calls-back-to-the-host). |
| `Busy` | Check conflicting calls, scope quotas and ongoing lifecycle changes before retrying. |
| `Io` on successful return | Check output stream close results and host-side publication order. |
| `WorkerExited` | Read `Diagnostics(id)` and event history collected by the host. Check crashes and cancellation handling before creating a fresh handle. |

---
name: huxerui-pluginkit
description: >-
  Design, implement, integrate, package, and troubleshoot Lib-PluginKit v1 contracts, host integrations,
  and in-process or worker-isolated C++20 plugins for HuxerUI applications. Use when declaring HPK_REMOTE
  interfaces, writing plugins with HPK_EXPORT_PLUGIN, adding headless Subscription<T> engines, remote
  Views, HostServices, receivers, concurrent or background-thread synchronous calls, SyncWait, or
  configuring hpk_add_sdk, hpk_add_plugin, hpk gen/pack/bundle, and plugin lifecycle flows.
---

# HuxerUI Lib-PluginKit v1 Development

Use this skill when authoring plugin SDK contracts, host `PluginManager` integrations, or standalone plugin packages targeting Lib-PluginKit v1 (`InProcess` and `WorkerProcess` across Windows, macOS, Linux, Android, and iOS).

## Choose the Right Operation Shape

| Use Case | Recommended Signature | Notes |
| --- | --- | --- |
| UI-thread async RPC | `Task<T> Method(Args...)` | Non-blocking, supports `AsyncInputStream`/`AsyncOutputStream`, `Receiver`, `HostService`, cooperative cancel. |
| Same-handle concurrent calls | `HPK_CONCURRENT` on class or method | Default is concurrent *across* handles, serialized *within* one handle. Works on both `Task` and sync extension methods. |
| Headless background push (LSP, DAP, ADB, Gradle, agents) | `HPK_CONCURRENT Task<Subscription<T>> Open(...)` | 1-RTT handshake `T` (or `void`); push events from background threads via `ctx.Post` -> `ctx.Launch`; per-scope quota of 4 in-flight callbacks. |
| Embedded plugin UI | `View MakePanel(...)` (sync by value) | Never return `Task<View>`. Requires `HuxerUI::RemoteRender` on host and plugin. |
| Background-thread sync C++ API | `T Parse(std::string_view, std::stop_token)` | Call from non-UI threads for queuing, `HPK_CONCURRENT` parallelism, `stop_token` cancel, and sync `HostService` calls. |
| Calling `Task<T>` from sync C++ thread | `plugins.SyncWait(task, stop)` or `SyncWait(scope, task, stop)` | Blocks a non-UI thread safely; fails fast with `ReentrantCall` if called on the HuxerUI application thread. |
| Host -> Plugin event callback | `std::shared_ptr<Receiver>` param | Receiver interface must be `HPK_REMOTE` in a **separate header** with `Task` methods taking value params only. |
| Plugin -> Host global capability | `GetService<Service>()->Method(...)` | Must be registered with `ProvideService<S>()` and explicitly granted in `InstallOptions::services`. |

## Non-Negotiable Rules & Common Pitfalls

1. **Separate headers for receivers**: A callback interface passed as `std::shared_ptr<R>` **must** live in its own SDK header, not the same header as the extension interface, and all its methods must return `Task<>` taking value types only.
2. **Value semantics on `Task` methods**: Never pass `const T&`, `std::string_view`, or `std::span<const std::byte>` to a `Task<>` method (C++20 lazy coroutines suspend past caller stack frames). Those borrowed types are valid on **synchronous** and `View` methods only.
3. **Never push directly from raw plugin threads**: Inside a `Subscription`, raw `std::thread`/`std::jthread` code must marshal via `ctx.Post([...] { (void)ctx.Launch(...); })` before calling receivers, streams, or `GetService<T>()`. Calling `client->OnEvent()` directly on a raw thread fails with `ReceiverClosed`/`Closed`.
4. **Never block the HuxerUI application thread on callbacks or `SyncWait`**: On the UI thread, sync worker calls return `CallbackUnavailable` for `HostService` and `Busy` on handle contention; `SyncWait` throws `ReentrantCall`. Always use `Task<>` on the UI thread, and use sync calls or `SyncWait` from background threads.
5. **Respect cooperative cancellation**: Long-running plugin work should check `co_await GetInvocationStopToken()`, accept `std::stop_token` (sync), or run inside `RunInvocationWorker()` / `ctx.RunWorker()`. Cooperative unwind within 5s keeps the worker process (and in-memory caches) alive; ignoring cancellation past 5s aborts the worker.
6. **Close every output stream on success**: Every `OutputStream` / `AsyncOutputStream` parameter must be closed with `Close()` / `CloseAsync()` before returning, or PluginKit fails the call with `ErrorCode::Io`.
7. **Match manifest factory order to `HPK_EXPORT_PLUGIN`**: For each extension point, the order of entries in `plugin.json` must match the order of `BindExtension<Interface, Impl>(Point)` calls in `HPK_EXPORT_PLUGIN(...)`.
8. **macOS signing & LLVM toolchain**: On macOS, run `codesign --force --sign - plugin.dylib` *before* `InspectPackage()` so the approval digest matches the signed binary. Set `HPK_LLVM_ROOT` (LLVM 18+ with `clang` and `libclang`) when running `hpk gen` or `hpk abi` because Apple Clang lacks `clang-c/Index.h`.

## Read by Task

- **Declaring contracts, modern C++20 wire types, structs, `WireCodec<T>`, streams, receivers, host services**: [references/contracts-and-types.md](references/contracts-and-types.md)
- **Threading model, `HPK_CONCURRENT`, background sync calls, `SyncWait`, `Subscription<T>` lifecycle, cancellation, `InProcess` vs `WorkerProcess`**: [references/runtime-and-threading.md](references/runtime-and-threading.md)
- **CMake integration (`hpk_add_sdk`, `hpk_add_plugin`, `hpk_use_worker`), manifests, `hpk pack`/`bundle`, Android/iOS, and `ErrorCode` troubleshooting**: [references/build-pack-troubleshoot.md](references/build-pack-troubleshoot.md)

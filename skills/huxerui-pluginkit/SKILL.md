---
name: huxerui-pluginkit
description: >-
  Develop and troubleshoot Lib-PluginKit v1 hosts, extension SDKs and plugins for HuxerUI.
  Use for PluginManager, HPK_REMOTE, HPK_EXPORT_PLUGIN, host services, receivers, streams,
  subscriptions, remote Views, plugin manifests, resources, settings, package approval and
  upgrades, bundled plugins, hpk_add_sdk, hpk_add_plugin, hpk_bundle_plugin or hpk pack/bundle.
---

# HuxerUI PluginKit v1

Identify the consuming project, target platform, PluginKit revision and host SDK first. Follow the project's build system. Check the actual public headers and generated bindings before changing a contract. Examples here use `using namespace huxerui;` and `namespace hpk = pluginkit;`.

## Choose the integration

| Task | Start here |
| --- | --- |
| Design a point, service or callback, select a signature, or fix generation errors | [Contracts and wire types](references/contracts-and-types.md) |
| Register points and services, approve or synchronize packages, render details and settings, upgrade or remove a plugin | [Host and packages](references/host-and-packages.md) |
| Implement plugin calls, manage Views and subscriptions, diagnose cancellation, reentry or shutdown | [Runtime and threading](references/runtime-and-threading.md) |
| Publish an SDK, build standalone or bundled plugins, ship multiple ABIs, set up Android or iOS, diagnose build and load errors | [Build, packaging and troubleshooting](references/build-pack-troubleshoot.md) |

## Make these decisions first

- **Execution.** An unmarked C++ interface with a shared `Contract<T>::Info` is in-process only. Use `HPK_REMOTE` on the interface for worker or mixed execution. Generated bindings keep in-process calls in C++ and use IPC for workers. Hosts call both through `handle->Method(...)`. iOS only supports worker execution via system app extensions.
- **Distribution.** Desktop apps can stage plugins beside the app with `hpk_bundle_plugin` and synchronize them at startup. For user installation, inspect a directory or a ZIP built with `hpk bundle`. On iOS choose an enabled system extension. Keep the package source separate from the choice of execution mode.
- **Lifetime.** Use a method for one operation, a `View` for mounted UI, or `Task<Subscription<T>>` for a continuing headless session. Use `Task` for calls that would block the application thread. A host passes a receiver as `std::shared_ptr<R>` for callbacks. Grant reusable host services separately. Both require an active managed scope for remote calls.

## Verify the change

Exercise the paths the change affects. For a contract change, regenerate the SDK, rebuild both ends and check each supported execution mode. For lifecycle changes, reuse the profile across launches and verify activation, teardown and persisted state. In a PluginKit checkout, use `examples/csv_import` for command-driven regressions and `examples/preview` with `examples/photo_filters` for mounted Views. Report separately what was built and what actually ran.

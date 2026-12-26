# Host integration and package lifecycle

Include `<huxerui/pluginkit.h>` and the SDK's generated `*.host.h` headers. The snippets use `namespace hpk = huxerui::pluginkit;`. Variables such as `source`, `profile`, `worker` and `configuration` come from the host.

## Start a manager

Keep one non-copyable `PluginManager` per writable profile on the HuxerUI application thread. Reopen that profile to recover installed packages, grants, enablement and saved settings. Register the host's points, services and trust policy on every launch.

```cpp
hpk::PluginManager plugins(profile, hpk::RuntimeDesc::Executable(worker), UseApplicationTaskScope());
plugins.RegisterExtensionPoint(csv_import::Importers);
plugins.RegisterExtensionPoint(csv_import::Exporters);
plugins.ProvideService<csv_import::ImportStatus>(status);
```

- Supply a worker executable on desktop, `RuntimeDesc::Android()` on Android or `RuntimeDesc::IOS()` on iOS. Desktop and Android can pass `std::nullopt` for an in-process-only manager. In `testing::UiTest` use the running test application's scope.
- Register every point exported by a package, including points the current screen never uses. Register each host service implementation once. Approval determines which packages may call it.
- Set the verifier before inspecting or synchronizing packages. Synchronize host-distributed packages first, then `co_await plugins.ApplyPendingChanges()` and inspect each result's `error` and `message` before creating handles. iOS returns an empty list.
- Keep the manager and its application scope alive for all uses. Release borrowed in-process interfaces, unmount plugin Views and close active subscriptions before `co_await plugins.Shutdown()`.

## Inspect and approve a user installation

Use a local `File` for a package directory or ZIP on desktop and Android. On iOS, use a `SystemExtensionCandidate` from `ListSystemExtensions()`. Guard platform-specific source and option fields with `HPK_PLATFORM_IOS`.

`SetPackageVerifier()` takes a function returning `PackageVerification{accepted, message}`. It runs on a background thread and calls can overlap. Use the borrowed `PackageVerificationSource` only during the callback. Verify the selected `package` and private `directory`, plus the exact `bundle` snapshot when present. On iOS check `system_extension` and the reported release identity. The host defines the publisher trust policy. A digest identifies bytes and cannot establish publisher identity by itself.

```cpp
const auto inspected = co_await plugins.InspectPackage(source, configuration);
if (!inspected.approval) {
  // Present the verifier's rejection without loading package artwork.
  co_return;
}
```

Show the package ID, version, selected target, requested privileges and optional `inspected.display`. Use the host's approval flow to authorize the exact snapshot, mode and service list. A verifier rejection leaves both `approval` and `display` empty. A successful inspection alone does not grant permission to install.

```cpp
hpk::InstallOptions options;
#if !HPK_PLATFORM_IOS
options.mode = hpk::ExecutionMode::WorkerProcess;
#endif
options.services = {std::string(hpk::Contract<csv_import::ImportStatus>::Info.id)};
co_await plugins.InstallPackage(source, *inspected.approval, std::move(options));
```

Use an empty service list unless access was granted. Installation and upgrades repeat verification. A ZIP approval binds both the selected payload digest and the entire archive digest. On `ApprovalMismatch` inspect again and obtain fresh approval. Use the installed payload digest for later changes.

## Synchronize host-distributed plugins

These APIs are available outside iOS. See [desktop staging](build-pack-troubleshoot.md#ship-plugins-with-a-desktop-app) for the build side. Keep the trusted distribution root separate from user downloads.

| Input | Operation |
| --- | --- |
| Directory of immediate `<id>/plugin.json` packages, no service grants | `co_await plugins.SyncBundledPackages(root, options)` with `BundledOptions`. Inspect each `BundledResult` for failure or restart. An enumeration error fails the scan. |
| One package, ZIP, custom layout or explicit grants | Inspect and approve, then `co_await plugins.SyncBundledPackage(source, *inspected.approval, options)` with the full `InstallOptions`. |

Directory sync defaults to worker execution. For trusted packages set `options.modes = {hpk::ExecutionMode::InProcess, hpk::ExecutionMode::WorkerProcess}` to prefer in-process. Fallback applies during mode and ABI validation only. Keep packages requiring grants out of this scan because a later scan replaces grants with an empty list.

Sync preserves enablement, data and compatible overrides across digest changes, including same-version rebuilds. It commits before lazy activation without running factories or migrations. A later activation failure leaves the new snapshot selected. `BundledStatus::RestartRequired` stages nothing. Sync again on the next launch. Active handles or workers can cause `Busy`.

Check `PluginInfo::origin` before offering actions. Ordinary install, upgrade and uninstall reject `PluginOrigin::Bundled`. Sync cannot take over a user installation. Omitting an ID preserves the installation. Remove it from the distribution and await `RemoveBundledPackage(id, digest)` to retire it while keeping data and settings.

## Discover and invoke extensions

- `ListPlugins()` returns installed snapshots. `ListExtensions(point)` returns eligible factories with optional `metadata_json`. Parse point-specific data in the host. An absent value differs from `"{}"`.
- `CreateExtension(point, plugin_id)` needs a unique match. For `Ambiguous`, select an `ExtensionInfo` and call `CreateExtension(point, candidate)`. Refresh candidates after replacement.
- `CreateExtensions(point)` or `CreateExtensions(point, plugin_id)` returns all matches in plugin ID and manifest order. No matches yields an empty vector.
- Creation is synchronous. Generated handles defer instance creation until a sync call or an awaited Task. Unmarked interfaces create the instance immediately. Call `handle->Name()` or `co_await handle->Format(request)` according to the declared signature. Dropping the move-only handle releases it. See [runtime and threading](runtime-and-threading.md) for retained scopes.

## Display package details and settings

Keep `PackageInfo::name`, `description` and `icon` as manifest declarations. Use `PackageInspection::display` for previews. For installed packages, capture the host's `UseService<Resources>()->Configuration()` in the UI and await `plugins.GetPackageDisplayInfo(id, configuration)`. This verifies the committed snapshot without activating the plugin, including while disabled. Use the returned `name`, optional `description` and `Image(*display.icon)` when present. The returned assets own their data. Refresh on digest, locale or display scale changes. Never reconstruct profile paths.

`plugins.GetSettings(id, locale)` works while disabled. Render `schema` in declaration order, using the resolved titles, descriptions and option titles. Show `effective` values and edit the **complete** `overrides` map. Store enum option values independently of localized titles.

```cpp
auto settings = plugins.GetSettings(id, locale);
auto edits = settings.overrides;
edits.insert_or_assign("max_rows", std::int64_t{500});
co_await plugins.SetSettingsAsync(id, settings.revision, std::move(edits));
```

Erase a key to restore its default. Reload on `SettingsChanged` and present `SettingsValidationError::Issues()` for invalid edits. The plugin reads a shared snapshot from `PluginContext::Settings()` at activation. Compare `active_revision` with `revision` to detect pending edits. To apply them immediately to an enabled plugin, disable, re-enable and acquire new handles.

## Manage user-installed packages

- Await `SetEnabled(id, false)` to stop all factories in the package. Enabling allows fresh handles. Release unmarked in-process handles before waiting for teardown.
- Inspect the replacement, then await `UpgradePackage(source, approval)` with `UpgradeApproval{installed_digest, *inspected.approval, grants}`. Supply the complete service list. A local package can keep its version if the digest changes. The same digest cannot change grants through this operation.
- Workers and unloaded in-process modules can update immediately. Replacing a different in-process digest already selected in this process stages the upgrade and returns `UpgradeStatus::RestartRequired`. Apply it in a fresh host process via `ApplyPendingChanges()`.
- An enabled upgrade probes activation and every factory on copied data before committing. Failure or interruption keeps the last committed snapshot. A failed in-process probe can require a restart. Disabled packages remain disabled. Only compatible overrides survive replacement.
- Await `UninstallPackage(id, digest)` to keep data and settings, or pass `PluginDataPolicy::Delete` explicitly. `CleanupPending` means removal committed and cleanup will retry. iOS removes the host registration. The provider owns physical cleanup of its data.

Keep the move-only token from `SubscribeEvents(handler)` and take an initial catalog snapshot. Callbacks run on the application scope after state changes with no replay. Copy any event fields needed after the callback. Read `Diagnostics(id)` for current runtime state and the latest failure in this manager session. Use `Error::Code()` for decisions and `ErrorName()` for logs.

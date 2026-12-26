#pragma once

/// @file
/// @brief Host API for plugin profiles, package approval, and typed extension instances.
///
/// Link HuxerUI::PluginKit and include the generated host header for each HPK_REMOTE interface.
/// Supply a RuntimeDesc to enable the platform worker backend. In-process packages
/// use the same C++ SDK and active HuxerUI Runtime as the host.

#include <huxerui/pluginkit/detail/extension.h>
#include <huxerui/pluginkit/detail/platform.h>
#include <huxerui/pluginkit/detail/subscription.h>

#include <huxerui/file.h>
#include <huxerui/resource.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

namespace huxerui::pluginkit {

/// @brief Describes the runtime for packages approved for worker execution.
///
/// PluginManager starts workers on demand. The host selects a mode at installation or bundled sync.
class RuntimeDesc {
public:
#if HPK_PLATFORM_IOS
  /// @brief Uses externally installed iOS 26 App Extensions through the native PluginKit bridge.
  static RuntimeDesc IOS();
#else
  /// @brief Uses the four private Android Service processes registered in the host APK.
  /// Several packages can share a process. A process failure closes all its package activations.
  static RuntimeDesc Android();

  /// @brief Uses the deployed hpk-worker executable on Windows, macOS, or Linux.
  /// @param executable Worker path. PluginManager resolves relative paths when constructed.
  static RuntimeDesc Executable(const File& executable);
#endif

private:
#if HPK_PLATFORM_IOS
  RuntimeDesc() = default;
#else
  explicit RuntimeDesc(std::optional<File> executable);
  std::optional<File> executable_;
  friend class PluginManager;
#endif
};

#if HPK_PLATFORM_IOS
/// @brief An App Extension made available to this app by iOS.
/// @see PluginManager::ListSystemExtensions()
class SystemExtensionCandidate {
public:
  /// @brief Bundle identifier reported by ExtensionFoundation for this extension.
  std::string_view BundleIdentifier() const noexcept { return bundle_id_; }
  /// @brief Localized name supplied by the operating system for display in the picker.
  std::string_view DisplayName() const noexcept { return name_; }

private:
  SystemExtensionCandidate(std::string bundle_id, std::string name)
      : bundle_id_(std::move(bundle_id)), name_(std::move(name)) {}
  std::string bundle_id_;
  std::string name_;
  friend class PluginManager;
};
#endif

/// @brief Default time budget for a managed extension call, including time spent queued.
inline constexpr auto DefaultTimeout = std::chrono::milliseconds(5000);

/// @brief The exact payload and container the host approved after inspection.
struct PackageApproval {
  /// Digest of the directory package or the verified system extension release.
  std::string digest;
#if !HPK_PLATFORM_IOS
  /// Digest of the full ZIP, including any files added by the publisher. Empty for directory sources.
  std::optional<std::string> bundle_digest;
#endif

  /// Compares the full snapshot approval, including the container when present.
  friend bool operator==(const PackageApproval&, const PackageApproval&) = default;
};

/// @brief Execution mode and service grants for an approved package.
///
/// InstallPackage() and SyncBundledPackage() persist these options with the approved digest.
/// A single-package sync replaces the entire previous approval, including the service list.
struct InstallOptions {
#if !HPK_PLATFORM_IOS
  /// Approved execution mode, which must be declared by the package. Defaults to WorkerProcess.
  ExecutionMode mode = ExecutionMode::WorkerProcess;
#endif
  /// Up to 64 distinct registered service contract IDs. An empty list grants no service access.
  /// Each service granted to a worker package must have generated bindings.
  std::vector<std::string> services;
};

/// @brief Host approval to replace the installed snapshot with a specific inspected release.
struct UpgradeApproval {
  /// Digest of the installed snapshot shown to the user.
  std::string expected_digest;
  /// Approval from InspectPackage() for the exact replacement.
  PackageApproval replacement;
  /// Complete list of service grants for the replacement. An empty list grants no services.
  std::vector<std::string> services;
};

/// @brief Whether an approved package upgrade has taken effect.
enum class UpgradeStatus {
  /// The approved snapshot and grants are current, including a repeat approval of the same local package.
  Applied,
  /// The replacement is staged for ApplyPendingChanges() in a new host process.
  RestartRequired,
};

/// @brief Result of applying one pending in-process upgrade at startup.
struct PendingChangeResult {
  /// Identifier of the plugin affected by the upgrade.
  std::string plugin_id;
  /// Failure category, if the previous snapshot was kept.
  std::optional<ErrorCode> error;
  /// Diagnostic for a failed upgrade.
  std::string message;
  /// True if this process must exit before it can load the selected snapshot.
  bool restart_required = false;
};

/// @brief What to do with the plugin's data and saved settings when uninstalling a package.
enum class PluginDataPolicy {
  /// Retain data and reuse compatible settings on a later installation with the same plugin identifier.
  Keep,
  /// Discard saved settings and delete the data directory after uninstall commits.
  Delete,
};

/// @brief Outcome after the installed package has been removed from the profile.
enum class UninstallStatus {
  /// The uninstall and requested file cleanup completed.
  Removed,
  /// Files remain in use or could not be removed. Opening the profile again retries cleanup.
  CleanupPending,
};

#if !HPK_PLATFORM_IOS
/// @brief Execution policy for a trusted directory of host-distributed plugin packages.
/// @see PluginManager::SyncBundledPackages()
struct BundledOptions {
  /// One or two distinct modes in preference order. Defaults to WorkerProcess only.
  /// The manager tries the next mode only for UnsupportedMode or ContractMismatch during package
  /// validation. A subsequent failure to load or activate the selected plugin never switches modes.
  std::vector<ExecutionMode> modes{ExecutionMode::WorkerProcess};
};

/// @brief Result of synchronizing a host-managed plugin without activating its code.
enum class BundledStatus {
  Installed,       ///< A new installation was committed.
  Updated,         ///< The package digest, execution mode or service grants changed.
  Unchanged,       ///< The snapshot and approval were already selected. Stored files may have been repaired.
  RestartRequired, ///< A different in-process digest is selected. Sync on the next launch. Nothing was staged.
  Failed,          ///< A directory entry failed to synchronize. See BundledResult::error.
};

/// @brief Outcome for one package directory processed by SyncBundledPackages().
struct BundledResult {
  /// Package ID expected from the directory name.
  std::string plugin_id;
  /// Whether the package was accepted, deferred or rejected.
  BundledStatus status;
  /// Failure category, present only for Failed.
  std::optional<ErrorCode> error;
  /// Diagnostic text when the package failed.
  std::string message;
};
#endif

/// @brief Literal UTF-8 text or a package string reference declared in the manifest.
using ManifestText = std::variant<std::string, StringResource>;

namespace detail {
struct ManifestParser;
}

/// @brief Describes one factory declared by a specific package snapshot.
///
/// Package inspection and catalog queries return this information before activation. The entry can select
/// the factory once its exact package snapshot is installed and enabled.
/// @see PluginManager::InspectPackage(), PluginManager::ListExtensions(), PluginManager::CreateExtension()
class ExtensionInfo {
public:
  /// @brief Returns the identifier of the declaring package.
  /// @return Reference valid for the lifetime of this entry.
  const std::string& PluginId() const noexcept { return plugin_id_; }

  /// @brief Returns the name of the extension point implemented by this factory.
  /// @return Reference valid for the lifetime of this entry.
  const std::string& Point() const noexcept { return point_; }

  /// Validated UTF-8 JSON object text. Formatting can differ from the manifest.
  /// An omitted metadata field yields std::nullopt. An empty object yields "{}". The host interprets the object.
  std::optional<std::string> metadata_json;

private:
  friend class PluginManager;
  friend struct detail::ManifestParser;
  ExtensionInfo(std::string_view plugin_id, std::string point, std::optional<std::string> metadata,
                std::string_view digest, std::uint32_t ordinal)
      : metadata_json(std::move(metadata)), plugin_id_(plugin_id), point_(std::move(point)), digest_(digest),
        ordinal_(ordinal) {}

  std::string plugin_id_;
  std::string point_;
  std::string digest_;
  std::uint32_t ordinal_;
};

/// @brief Setting editor and value type declared in the package manifest.
enum class SettingType {
  Boolean,     ///< Toggle backed by bool.
  Integer,     ///< Signed 64-bit integer with optional inclusive bounds.
  String,      ///< Free-form UTF-8 text.
  Enumeration, ///< Choice from a declared list of UTF-8 values.
};

/// @brief One choice in an enumeration setting.
struct SettingOption {
  /// Stable value used in the profile and in plugin code.
  std::string value;
  /// Label shown in the host editor.
  ManifestText title;
};

/// @brief A validated manifest declaration used to build a setting editor.
struct SettingDefinition {
  /// Stable key used to address the setting. It follows the manifest identifier syntax.
  std::string key;
  /// Determines the editor, value type, and applicable constraints.
  SettingType type;
  /// Label shown in the host editor.
  ManifestText title;
  /// Additional text supplied by the plugin author, if any.
  std::optional<ManifestText> description;
  /// Effective value when the host has saved no override for this key.
  SettingValue default_value;
  /// Inclusive lower bound for an integer, if declared.
  std::optional<std::int64_t> minimum;
  /// Inclusive upper bound for an integer, if declared.
  std::optional<std::int64_t> maximum;
  /// Choices in manifest order for an enumeration. Empty for other types.
  std::vector<SettingOption> options;
};

/// @brief Metadata, settings schema, and SHA-256 digest of a plugin release.
///
/// Directory packages hash plugin.json, the plugin library, and files under resources. Records are
/// sorted by relative UTF-8 path. Each record contains the path with forward slashes,
/// one NUL byte, and the 64 lowercase hexadecimal SHA-256 digits of the file's exact bytes.
/// On iOS the digest binds the system bundle identifier to the release description supplied by the App Extension.
struct PackageInfo {
  /// Package identifier used as the catalog key.
  std::string id;
  /// Package version declared in the manifest.
  std::string version;
  /// Digest of the selected payload, also used to identify installed packages.
  std::string digest;

  /// Optional display name as declared. The stable catalog key remains id.
  std::optional<ManifestText> name;
  /// Optional description as declared, retaining any package string reference.
  std::optional<ManifestText> description;
  /// Image key in this package. Use PackageDisplayInfo to render it in the host.
  std::optional<ImageResource> icon;

  /// Execution modes advertised by the package for this target. InstallPackage() approves one of them.
  std::vector<ExecutionMode> execution_modes;
  /// Shared SDK and C++ build identity checked in-process, and in both Android execution modes.
  std::string cpp_abi;

  /// Factories in manifest order, up to HPK_MAX_EXTENSIONS. Several factories may implement the same point.
  std::vector<ExtensionInfo> extensions;
  /// Setting declarations in manifest order, retaining their literal labels or package string resource identities.
  std::vector<SettingDefinition> settings_schema;
};

/// @brief Owned presentation of one package for a specific locale and display scale.
///
/// Values remain usable after inspection, upgrade, or removal. Refresh them when the UI configuration
/// or the selected package changes. Treat this content as supplied by the plugin author.
struct PackageDisplayInfo {
  /// Localized name, falling back to the package ID when the manifest omits the name.
  std::string name;
  /// Localized description, if declared.
  std::optional<std::string> description;
  /// Resolved ImageAsset or VectorAsset ready for Image(), if declared.
  std::optional<ImageVariant> icon;
};

/// @brief The host verifier's decision for one prepared package.
struct PackageVerification {
  /// True to allow the package to be approved and installed.
  bool accepted;
  /// Optional diagnostic to present with the decision.
  std::string message;
};

/// @brief Read-only snapshot provided to a host verifier for the duration of the callback.
struct PackageVerificationSource {
  /// Parsed manifest and digest of the selected payload. Resource lookup follows verifier acceptance.
  const PackageInfo& package;
#if HPK_PLATFORM_IOS
  /// System identity of the extension that supplied the inspected release description.
  const SystemExtensionCandidate& system_extension;
#else
  /// Private copy of the directory package for the current ABI.
  const File& directory;
  /// Private copy of the exact ZIP bytes, if the source is a bundle.
  const std::optional<File>& bundle;
#endif
};

/// @brief Synchronous host trust policy over an inspected release.
/// Called on a background thread outside the manager mutex. Calls can overlap.
/// Keep captured state thread-safe and use snapshot paths only until the callback returns.
using PackageVerifier = std::function<PackageVerification(const PackageVerificationSource&)>;

/// @brief The selected payload and trust decision shown before package approval.
struct PackageInspection {
  /// Metadata for the current process ABI.
  PackageInfo package;
  /// Resolved from the inspected snapshot before temporary files are removed. Absent on rejection.
  std::optional<PackageDisplayInfo> display;

  /// The target selected for this process.
  std::string target;
#if !HPK_PLATFORM_IOS
  /// Platforms and ABIs listed by the bundle. Empty for a directory source.
  std::vector<std::string> bundle_targets;
#endif

  /// Host verifier decision, absent when no verifier was registered.
  std::optional<PackageVerification> verification;
  /// Exact snapshot to approve. Absent when verification rejects the package.
  std::optional<PackageApproval> approval;
};

/// @brief Ownership recorded by the host's installation or synchronization operation.
///
/// The manager persists ownership in the profile. A package manifest cannot claim an existing ID
/// or switch its owner. Profiles without an origin field treat the installation as User.
enum class PluginOrigin {
  User,    ///< Installed and upgraded through the ordinary user approval flow.
  Bundled, ///< Shipped and updated by the host. Users can change settings and enablement.
};

/// @brief Snapshot of an installed plugin and its activation status.
struct PluginInfo {
  /// Metadata for the approved package snapshot.
  PackageInfo package;
  /// Installation ownership, independent of execution mode. Only the host can remove a bundled plugin.
  PluginOrigin origin = PluginOrigin::User;

  /// Persisted enablement flag.
  bool enabled;
  /// Execution mode selected at installation or by the most recent bundled sync.
  ExecutionMode mode;
  /// Process ID of a connected worker, if available. Empty for in-process plugins and iOS App Extensions.
  /// Several Android packages can share a PID. Each activation belongs to one package and generation.
  std::optional<std::uint32_t> worker_pid;

  /// Replacement staged by UpgradePackage(). A deferred bundled sync leaves this field empty.
  std::optional<PackageInfo> pending_upgrade;
};

/// @brief An owned view of the committed settings and the current activation's revision.
struct SettingsSnapshot {
  /// Declarations in manifest order. All display text holds resolved strings for the requested locale.
  std::vector<SettingDefinition> schema;
  /// One effective value per declared key, with saved overrides applied to the defaults.
  SettingValues effective;
  /// Explicitly saved values. Remove a key from this map to use its default on the next save.
  SettingValues overrides;
  /// Opaque revision to pass to SetSettingsAsync() when saving an edit to this snapshot.
  std::string revision;
  /// Revision of the running activation, or std::nullopt while the plugin is inactive or transitioning.
  std::optional<std::string> active_revision;
};

/// @brief Reason a proposed override failed validation.
enum class SettingIssueKind {
  UnknownKey,    ///< No setting with this key is declared.
  TypeMismatch,  ///< The value does not have the declared type.
  OutOfRange,    ///< An integer exceeds one of the declared bounds.
  UnknownOption, ///< The string does not match a declared choice value.
  InvalidText,   ///< The string is not valid UTF-8.
};

/// @brief Validation failure associated with a single setting key.
struct SettingIssue {
  /// Key of the rejected override.
  std::string key;
  /// Constraint the override violated.
  SettingIssueKind kind;
};

/// @brief InvalidArgument error containing the rejected settings from a single save attempt.
class SettingsValidationError : public Error {
public:
  /// @brief Creates a validation error with the collected field issues.
  /// @param issues Failures identified before committing the proposed overrides.
  explicit SettingsValidationError(std::vector<SettingIssue> issues)
      : Error(ErrorCode::InvalidArgument, "Plugin settings failed validation"), issues_(std::move(issues)) {}

  /// @brief Returns the rejected fields and their reasons in key order.
  /// @return Reference valid for the lifetime of this error.
  const std::vector<SettingIssue>& Issues() const noexcept { return issues_; }

private:
  std::vector<SettingIssue> issues_;
};

/// @brief Catalog or runtime change reported by a plugin manager.
enum class PluginEventKind {
  CatalogChanged,   ///< A catalog change committed. See PluginEvent::change.
  Activated,        ///< The selected package completed activation.
  ActivationFailed, ///< The selected package could not activate.
  Stopped,          ///< A runtime generation finished retiring. See PluginEvent::stop_reason.
  WorkerExited,     ///< A worker exited unexpectedly, including while idle.
  UpgradeFailed,    ///< An accepted replacement failed. See PluginEvent::package for the candidate.
};

/// @brief Change to the committed catalog.
enum class PluginCatalogChange {
  Installed,      ///< A newly installed package became available.
  Enabled,        ///< The installed package was enabled.
  Disabled,       ///< The package was disabled and admission to new calls closed.
  UpgradePending, ///< A replacement was approved for application after host restart.
  Upgraded,       ///< A replacement or a change to a bundled package's approval was committed.
  Uninstalled,    ///< The package was removed from the catalog.
  SettingsChanged, ///< A new settings revision committed. It takes effect on the next activation.
};

/// @brief Runtime state of an installed package, independent of its enablement.
enum class PluginRuntimeState {
  Inactive,   ///< No activation is running.
  Activating, ///< The package is being verified, loaded, or activated.
  Active,     ///< The package completed activation and is available for calls.
  Stopping,   ///< The existing runtime is being retired.
  Faulted,    ///< The most recent runtime attempt failed or terminated unexpectedly.
};

/// @brief Reason for retiring a runtime generation.
enum class PluginStopReason {
  Disabled,         ///< The host disabled the package.
  Upgrading,        ///< The host is validating or applying a replacement.
  Uninstalled,      ///< The host is uninstalling the package.
  Shutdown,         ///< The manager or a temporary activation is shutting down.
  Cancelled,        ///< Cancelling an active exchange retired its worker.
  DeadlineExceeded, ///< An exchange timed out and its worker was retired.
  TransportError,   ///< A failed exchange required retiring the worker.
};

/// @brief Operation stage in which PluginKit detected a failure.
enum class PluginFailureStage {
  VerifyPackage,     ///< Checking the selected package and its approval.
  StagePackage,      ///< Staging the approved package snapshot.
  RetirePrevious,    ///< Retiring the installed runtime before a change.
  PrepareData,       ///< Preparing the candidate package and its data copy.
  StartWorker,       ///< Starting the worker process.
  Activate,          ///< Loading the module, validating its descriptor, or running its activation hook.
  ValidateFactories, ///< Probing the replacement's factories.
  Commit,            ///< Writing the resulting profile state.
  Exchange,          ///< Exchanging an IPC request or callback.
  WorkerExit,        ///< Observing an unexpected process exit.
};

/// @brief Structured failure details for an event or a diagnostic snapshot.
struct PluginFailure {
  /// Stage at which the failure was observed.
  PluginFailureStage stage;
  /// Stable category for host decisions.
  ErrorCode code;
  /// UTF-8 diagnostic summary, at most 1 KiB.
  std::string message;
  /// Native exit code when the process exited with a status and one was available.
  std::optional<std::uint32_t> exit_code;
  /// Native signal when the process was terminated by a signal and one was available.
  std::optional<int> signal;
};

/// @brief Owned snapshot of one catalog or runtime change.
struct PluginEvent {
  /// The reason for the notification.
  PluginEventKind kind;
  /// Increasing event sequence within this manager session.
  std::uint64_t sequence;
  /// Wall clock time when the library recorded the event.
  std::chrono::system_clock::time_point time;
  /// Affected snapshot. Upgrade events identify the replacement and uninstall identifies the removed package.
  PluginIdentity package;
  /// Manager-local activation number, when the event refers to a runtime generation.
  std::optional<std::uint64_t> generation;
  /// Process ID of the affected worker, including after exit, when one was started.
  std::optional<std::uint32_t> worker_pid;
  /// Committed catalog action for CatalogChanged.
  std::optional<PluginCatalogChange> change;
  /// Retirement reason for Stopped.
  std::optional<PluginStopReason> stop_reason;
  /// Failure details when the event records a management or runtime failure.
  std::optional<PluginFailure> failure;
};

/// @brief Installed and runtime state of a plugin, with its latest failure in this manager session.
struct PluginDiagnostics {
  /// Current installed package, enablement, mode, available worker PID, and any pending upgrade.
  PluginInfo plugin;
  /// Current runtime state of the installed package.
  PluginRuntimeState state = PluginRuntimeState::Inactive;
  /// Generation of the activating, active, or stopping runtime, when present.
  std::optional<std::uint64_t> generation;
  /// True when a new host process is needed to load the currently installed in-process snapshot.
  bool restart_required = false;
  /// Most recent recorded failure, which may refer to a previous generation or a rejected upgrade candidate.
  std::optional<PluginEvent> last_failure;
};

namespace detail {
struct PluginEventSubscriber;
}

/// @brief Move-only subscription to plugin manager events.
///
/// Keep the handle on the owning application thread. Its destruction cancels pending deliveries to
/// this subscriber. A callback already running can return normally, including when it releases its
/// own subscription. A handle can outlive the manager.
class PluginEventSubscription {
public:
  /// Creates an empty subscription.
  PluginEventSubscription() noexcept = default;
  /// Transfers the subscription and leaves the original handle empty.
  PluginEventSubscription(PluginEventSubscription&&) noexcept = default;
  /// Releases the current subscription and takes ownership of the supplied subscription.
  PluginEventSubscription& operator=(PluginEventSubscription&& other) noexcept;
  PluginEventSubscription(const PluginEventSubscription&) = delete;
  PluginEventSubscription& operator=(const PluginEventSubscription&) = delete;
  /// Cancels delivery to this subscriber.
  ~PluginEventSubscription();

private:
  friend class PluginManager;
  explicit PluginEventSubscription(std::weak_ptr<detail::PluginEventSubscriber> subscriber);
  void Release() noexcept;
  std::weak_ptr<detail::PluginEventSubscriber> subscriber_;
};

/// @brief Move-only owner of one extension instance in the package's approved execution mode.
///
/// Call published methods through operator->() on the owning application thread. Generated bindings keep the
/// interface's synchronous and Task signatures. In-process calls invoke the implementation through C++ and
/// worker calls use IPC.
///
/// Destroying the handle releases the instance automatically. A managed call already in progress can retain
/// the instance until it finishes. A lazy call started after the handle is released fails with Closed.
/// For an interface published only in process, keep the handle alive until all uses of the borrowed object,
/// including Tasks that access it, have finished. Release these handles before awaiting disable or shutdown.
///
/// Keep the handle alive while a returned View is mounted. A worker view opens its render session on mount
/// and displays startup or disconnect errors in the view. Remove an in-process view before releasing this
/// handle or stopping its package.
/// @tparam Interface Published C++ interface of the instance.
/// @see PluginManager::CreateExtension()
template<class Interface>
class ExtensionHandle {
public:
  /// @brief Transfers ownership from another handle, leaving the source empty.
  ExtensionHandle(ExtensionHandle&&) noexcept = default;

  /// @brief Releases this instance and takes ownership from another handle.
  /// @param other Source handle, left empty after the transfer unless it is this handle.
  /// @return This handle.
  ExtensionHandle& operator=(ExtensionHandle&& other) noexcept {
    if (this != &other) {
      if (target_) target_->Release();
      adapter_ = std::move(other.adapter_);
      target_ = std::move(other.target_);
    }
    return *this;
  }

  /// @brief Releases the instance when the handle leaves scope.
  ~ExtensionHandle() { if (target_) target_->Release(); }

  /// @brief Borrows the interface for normal C++ method calls.
  /// @return Pointer to the generated interface adapter or to the in-process object for an unmarked contract.
  /// Use it while this handle owns the instance and the plugin is active.
  /// @throws Error With Closed if the handle has moved or its instance has been retired.
  Interface* operator->() const {
    if (!target_) throw Error(ErrorCode::Closed, "The extension handle is closed");
    target_->Check();
    return adapter_ ? adapter_.get() : static_cast<Interface*>(target_->BorrowLocal());
  }

private:
  friend class PluginManager;
  explicit ExtensionHandle(std::shared_ptr<detail::ExtensionTarget> target) : target_(std::move(target)) {
    if constexpr (requires { typename Contract<Interface>::Extension; }) {
      try {
        adapter_ = std::make_unique<typename Contract<Interface>::Extension>(target_);
      } catch (...) {
        target_->Release();
        throw;
      }
    } else {
      // A native-only interface exposes the real object, so acquire it with the handle.
      try {
        (void)target_->BorrowLocal();
      } catch (...) {
        target_->Release();
        throw;
      }
    }
  }

  std::shared_ptr<detail::ExtensionTarget> target_;
  std::unique_ptr<Interface> adapter_;
};

/// @brief Owns a plugin profile and activates approved packages in their selected execution modes.
///
/// On each launch, register the extension points, host services and optional package verifier. If the host
/// ships plugins, synchronize them before loading modules. Await ApplyPendingChanges() for staged upgrades,
/// then query the catalog and create extensions. Reopening the profile restores installations, ownership,
/// enablement, approvals and settings. The host supplies its bundled package sources on each sync.
///
/// Each profile has a single owning manager. Coordinate its destruction with callers.
/// Use the owning HuxerUI application thread for extension handles and manager operations. Catalog queries remain
/// available during host service and receiver callbacks. Calls across distinct handles run concurrently; calls on
/// the same handle are serialized unless marked with HPK_CONCURRENT. A synchronous call reports Busy while the
/// handle has another active call.
/// Workers run under the host's user account and provide process fault isolation for trusted plugins.
///
/// The CSV example assumes the point is registered and its package is approved and installed.
/// @code{.cpp}
/// #include "csv_contract.host.h"
///
/// huxerui::Task<csv_import::ImportResult> ReadTable(huxerui::pluginkit::PluginManager& plugins,
///                                                const huxerui::pluginkit::ExtensionInfo& candidate,
///                                                std::shared_ptr<csv_import::ImportProgress> progress,
///                                                huxerui::AsyncInputStream input) {
///   auto importer = plugins.CreateExtension(csv_import::Importers, candidate);
///   co_return co_await importer->Import(std::move(input), std::move(progress));
/// }
/// @endcode
/// @see ExtensionPoint, ExtensionHandle
class PluginManager {
public:
  /// @brief Creates or opens the profile and takes its exclusive lock.
  /// Reopening the profile restores installed packages, approvals, enablement, and saved settings.
  /// @param profile_directory Directory for the catalog and approved package snapshots.
  /// @param runtime Platform worker runtime, started on demand. Pass
  /// std::nullopt to allow only in-process packages.
  /// @param callbacks Owning HuxerUI application task scope used for managed in-process calls and for host
  /// service and receiver callbacks. Keep it running until Shutdown() completes.
  /// @throws Error With ProfileBusy if another manager holds the lock, or Io if the profile cannot be read.
  /// InvalidArgument reports a runtime descriptor for a different platform.
  /// @throws std::filesystem::filesystem_error If path resolution or profile directory creation fails.
  PluginManager(const File& profile_directory, const std::optional<RuntimeDesc>& runtime, TaskScope callbacks);

  /// @brief Each profile lock belongs to one manager.
  PluginManager(const PluginManager&) = delete;
  /// @brief A manager retains ownership of the profile it opened.
  PluginManager& operator=(const PluginManager&) = delete;

  /// @brief Stops plugin admission and closes extension handles.
  /// Await Shutdown() before destruction to drain in-process work while the application scope can still run.
  /// Pending tasks can retain the profile lock until their transport work finishes.
  ~PluginManager();

  /// @brief Stops admission and waits for active plugin generations to finish teardown.
  /// Release handles to unmarked in-process interfaces before awaiting shutdown. Teardown waits for managed
  /// in-process work to finish and gives each worker a bounded shutdown budget.
  /// @return Lazy task to await before retiring the application task scope.
  /// @throws Error With ReentrantCall when awaited from a host callback.
  Task<void> Shutdown();

  /// @brief Registers a point and copies the generated contract identity into this manager.
  /// @tparam Interface Published interface with a Contract specialization. Worker packages require HPK_REMOTE bindings.
  /// @param point Identifier that contributions use in their manifests.
  /// @throws Error With InvalidArgument for invalid contract metadata or an invalid or duplicate point identifier.
  /// @throws Error With Closed after shutdown or ReentrantCall while a host callback is active on this thread.
  template<class Interface>
  void RegisterExtensionPoint(ExtensionPoint<Interface> point) {
    Register(point.id, Contract<Interface>::Info, requires { typename Contract<Interface>::Extension; });
  }

  /// @brief Registers a host service once. InstallOptions authorizes its use per package.
  ///
  /// Register before approving a new package or creating handles for an installed package. A plugin activation
  /// uses the registrations selected from its saved service grants. Registrations last for this manager.
  ///
  /// Managed Task service calls run in the manager's application task scope and may interleave for different
  /// plugins. Synchronous service calls from synchronous in-process invocations run on the caller's stack.
  /// ListPlugins() and ListExtensions() can be called inside a handler. Management and managed invocations
  /// are subject to reentry checks. A change applied by the handler persists if the outer call fails.
  /// @tparam Interface Service interface with a Contract specialization. Worker service contracts require
  /// HPK_REMOTE bindings and accept no receiver parameters.
  /// @param implementation Service object retained by the manager and by activations that can call it.
  /// @throws Error With InvalidArgument for an empty implementation, invalid metadata, or duplicate registration.
  /// @throws Error With Closed after shutdown or ReentrantCall while a host callback is active on this thread.
  /// @see InstallOptions, GetService()
  template<class Interface>
  void ProvideService(std::shared_ptr<Interface> implementation) {
    if constexpr (requires { typename Contract<Interface>::Extension; }) {
      static_assert(requires { Contract<Interface>::HostService; },
                    "A remote host service cannot use receivers, views, subscriptions, HPK_CONCURRENT, std::stop_token, or sync streams");
    }
    auto dispatch = detail::BindCallback(implementation);
    Provide(Contract<Interface>::Info, std::move(implementation), std::move(dispatch));
  }

  /// @brief Registers the host trust policy for inspection, installation, upgrades and bundled sync.
  /// Register before synchronizing bundled packages or applying pending upgrades. Each operation
  /// captures the policy when it starts. A directory sync verifies even a previously installed digest.
  /// @param verifier Callback that accepts or rejects a private snapshot, or an empty function to clear it.
  /// @throws Error With Closed after shutdown or ReentrantCall from a host callback.
  void SetPackageVerifier(PackageVerifier verifier);

#if HPK_PLATFORM_IOS
  /// @brief Lists matching App Extensions that the user has enabled in the system browser.
  /// @return Snapshot of system candidates, including extensions not registered in this profile.
  std::vector<SystemExtensionCandidate> ListSystemExtensions() const;

  /// @brief Inspects the release advertised by a system extension before its plugin activation.
  /// @param source Candidate from ListSystemExtensions(). It must still be available when awaited.
  /// @param configuration Locale and display scale for the preview. Does not affect approval.
  /// @return The manifest and verifier decision, plus display information and approval on acceptance.
  /// @throws Error With InvalidPackage for an invalid resource reference or InvalidArgument for an invalid display scale.
  Task<PackageInspection> InspectPackage(SystemExtensionCandidate source, ResourceConfiguration configuration = {});

  /// @brief Registers an approved system extension and its services in this profile.
  /// @param source The system candidate used for inspection.
  /// @param approval The approved release of that candidate.
  /// @param options Host services granted to the extension. Execution uses its system process.
  Task<void> InstallPackage(SystemExtensionCandidate source, PackageApproval approval, InstallOptions options = {});

  /// @brief Adopts a new approved release of an extension already updated through iOS.
  /// @param source The candidate for the same system extension.
  /// @param approval The installed digest, inspected replacement, and complete service grants.
  Task<UpgradeStatus> UpgradePackage(SystemExtensionCandidate source, UpgradeApproval approval);
#else
  /// @brief Inspects a local directory or bundle before any plugin code runs.
  /// @param source Local directory or ZIP bundle to snapshot when the Task runs. A bundle is recognized
  /// by its contents and can have any filename suffix.
  /// @param configuration Locale and display scale for the preview. Does not affect approval.
  /// @return Package metadata, selected target and verifier decision, plus display information and approval on acceptance.
  /// @throws Error With InvalidPackage for malformed packages, missing targets or invalid resources,
  /// InvalidArgument for an invalid display scale, Io for failed file operations, or PayloadTooLarge
  /// when processing exceeds a package limit.
  Task<PackageInspection> InspectPackage(File source, ResourceConfiguration configuration = {});

  /// @brief Installs the approved snapshot and enables it for future extension creation.
  ///
  /// Only the current ABI's payload is installed. The verifier runs again on the private snapshot before
  /// it can be committed. Every declared point must be registered for the selected mode. Activation
  /// checks the library's factory contracts. Reinstalling the same payload and grants can repair
  /// stored files and preserves enablement.
  /// @param source Local directory or ZIP bundle that was inspected.
  /// @param approval Exact payload and container approved by the host.
  /// @param options Execution mode and host services included in the approval.
  /// @return Lazy Task. After admission, cancelling the wait lets the manager finish the transaction.
  /// @throws Error With ApprovalMismatch for changed bytes, PackageRejected for failed trust verification,
  /// ContractMismatch for an unregistered point or a different SDK identity, or UnsupportedMode for an
  /// unavailable mode. InvalidArgument reports invalid grants, AlreadyInstalled a different install or
  /// grant list, BundledPlugin a host-managed ID, and Busy an active plugin that needs repair.
  Task<void> InstallPackage(File source, PackageApproval approval, InstallOptions options = {});

  /// @brief Replaces an installed plugin with an approved local package.
  ///
  /// Use the same plugin identifier and installed execution mode. A different digest may reuse a version.
  /// Approving the current digest and service grants again returns Applied without activating the plugin.
  /// Changing grants through this operation requires a different digest.
  /// Verification runs before retiring the current generation. Validation of an enabled candidate runs
  /// OnActivate and constructs each factory on a copy of plugin data. The package, grants, data, and
  /// compatible settings are committed together. Disabled plugins stay disabled. An in-process upgrade
  /// can apply immediately until this process selects a different digest for the plugin. After that,
  /// restart the host and call ApplyPendingChanges() to re-verify and apply the staged replacement.
  /// @param source Local directory or ZIP bundle that was inspected.
  /// @param approval Installed digest, approval for the replacement, and its complete service grants.
  /// @return Lazy Task yielding the upgrade status. After admission, cancelling the wait lets the
  /// manager finish the transaction.
  /// @throws Error With ApprovalMismatch for changed bytes, PackageRejected for failed trust verification,
  /// InvalidArgument for changed grants on the same digest, BundledPlugin for a host-managed installation,
  /// NotFound for an uninstalled plugin, Busy for a concurrent change, or a validation or I/O failure.
  Task<UpgradeStatus> UpgradePackage(File source, UpgradeApproval approval);
#endif

  /// @brief Removes an installed plugin, its service grants, and any pending upgrade.
  ///
  /// Release handles that borrow native interfaces before awaiting uninstall. Loaded in-process libraries
  /// can remain mapped until host exit. The default policy preserves data and saved settings for a later install.
  /// On iOS, Delete clears the saved settings and retires the data directory for this profile. The
  /// provider's app controls physical deletion in its container.
  /// @param plugin_id Installed plugin identifier.
  /// @param expected_digest Digest of the installed snapshot being removed.
  /// @param data Policy for the plugin's current data directory and saved settings.
  /// @return Lazy Task that completes after uninstall and the first attempt to clean up files.
  /// @throws Error With BundledPlugin for a host-managed installation, ApprovalMismatch for a changed digest,
  /// NotFound for an uninstalled plugin, Busy for a concurrent change, or Io if the profile cannot be committed.
  Task<UninstallStatus> UninstallPackage(std::string_view plugin_id, std::string_view expected_digest,
                                         PluginDataPolicy data = PluginDataPolicy::Keep);

  /// @brief Applies upgrades staged in an earlier host process.
  ///
  /// Register extension points and host services and synchronize bundled packages first. Await this
  /// operation before creating extensions. Only UpgradePackage() stages pending changes. A failed
  /// candidate leaves the previous snapshot selected. If the candidate was loaded in process, its
  /// library stays mapped and loading the previous snapshot requires another host process.
  /// On iOS this returns an empty list because updates are installed by the system.
  /// @return Lazy Task yielding one result for each eligible pending change it attempted.
  /// @throws Error With Closed after shutdown or ReentrantCall from a host callback.
  Task<std::vector<PendingChangeResult>> ApplyPendingChanges();

#if !HPK_PLATFORM_IOS
  /// @brief Installs or refreshes one host-distributed package before creating extensions.
  ///
  /// A new package starts enabled. A refresh can reuse the version string and preserves enablement,
  /// the data directory and compatible settings. The manager commits the snapshot without running
  /// factories or OnActivate. If the next activation fails, the new snapshot remains selected.
  /// Use this operation for archives, custom layouts or packages requiring specific service grants.
  /// @param source Package directory or ZIP supplied by the host.
  /// @param approval Exact approval from InspectPackage(). The configured verifier runs again.
  /// @param options Execution mode and complete replacement list of service grants.
  /// @return Installed, Updated or Unchanged on success. RestartRequired leaves the current snapshot
  /// selected. Supply the package again in a new host process, as no pending upgrade is staged.
  /// @throws Error With AlreadyInstalled for a user installation, Busy if the generation is in use,
  /// ApprovalMismatch for changed bytes, PackageRejected for failed verification, or a validation or I/O error.
  /// @see SyncBundledPackages(), RemoveBundledPackage()
  Task<BundledStatus> SyncBundledPackage(File source, PackageApproval approval, InstallOptions options = {});

  /// @brief Synchronizes packages from a trusted host directory in plugin ID order.
  ///
  /// Only immediate subdirectories containing plugin.json are candidates. The manager skips archives
  /// and subdirectories without a manifest. It enumerates the root before committing any changes.
  /// Each package is verified and committed independently, with the same activation and data semantics
  /// as SyncBundledPackage(). A failed entry leaves other commits intact. Missing IDs remain installed.
  ///
  /// Directory sync replaces the service grants with an empty list, even for an unchanged digest.
  /// Keep packages that require host services outside this scan and use SyncBundledPackage() for them.
  /// @param directory Host-controlled root. Each candidate's directory name must match its manifest ID.
  /// @param options Permitted execution modes in preference order.
  /// @return One result per candidate. Failed entries carry an error code and a diagnostic message.
  /// @throws Error With Io for enumeration failure, InvalidArgument for an invalid mode list, Closed
  /// after shutdown or ReentrantCall from a host callback.
  /// @see BundledOptions, BundledResult, SetPackageVerifier()
  Task<std::vector<BundledResult>> SyncBundledPackages(File directory, BundledOptions options = {});

  /// @brief Retires a package no longer shipped by the host, retaining data and saved settings.
  ///
  /// Remove the package from the host distribution first. A later sync that includes the ID can
  /// reinstall it. Release handles that borrow native interfaces before awaiting removal.
  /// @param plugin_id Identifier of the bundled installation to retire.
  /// @param expected_digest Currently installed digest approved for removal.
  /// @return Removed when cleanup finishes or CleanupPending if files are still in use or could not be removed.
  /// @throws Error With InvalidArgument for a user installation, ApprovalMismatch for a stale digest,
  /// NotFound for a missing ID, Busy for a concurrent change, or Io if the profile cannot be committed.
  /// @see UninstallPackage(), PluginOrigin
  Task<UninstallStatus> RemoveBundledPackage(std::string_view plugin_id, std::string_view expected_digest);
#endif

  /// @brief Persists enablement and retires the active plugin when disabling it.
  ///
  /// Disabling stops admission. In-process teardown cancels managed calls, waits for tracked blocking work,
  /// and waits for handles that expose a native interface directly. Release those handles before disabling.
  /// Worker teardown allows up to DefaultTimeout for the running exchange and shutdown before termination.
  /// @param plugin_id Installed plugin identifier.
  /// @param enabled True to make all of the package's factories available, false to disable them.
  /// @return Lazy task that completes after persisting the change and finishing any teardown.
  /// @throws Error With NotFound if the plugin is absent, Closed after shutdown, or ReentrantCall from a host callback.
  Task<void> SetEnabled(std::string_view plugin_id, bool enabled);

  /// @brief Reads the installed catalog without activating plugins.
  /// @return Installed packages with ownership, enablement, execution mode, available worker PIDs and staged upgrades.
  /// @see GetPackageDisplayInfo(), ListExtensions()
  std::vector<PluginInfo> ListPlugins() const;

  /// @brief Resolves the current installed package's display information without activating it.
  ///
  /// Reads and verifies the private snapshot on a background thread. Disabled plugins are available.
  /// A staged upgrade becomes visible only after it commits.
  /// @param plugin_id Installed plugin identifier, copied before returning the lazy task.
  /// @param configuration UI locale and display scale. Missing translations use SDK fallback.
  /// @return Owned text and image assets, independent of the package directory.
  /// @throws Error With NotFound for an unknown ID, Closed after shutdown, PackageChanged if the
  /// snapshot changed, InvalidArgument for an invalid display scale, or InvalidPackage if a declared
  /// resource cannot be resolved.
  /// @see InspectPackage(), ListPlugins()
  Task<PackageDisplayInfo> GetPackageDisplayInfo(std::string_view plugin_id,
                                                ResourceConfiguration configuration = {}) const;

  /// @brief Reads the installed settings and resolves their display text from the plugin package.
  ///
  /// Use the current UI locale when building an editor. The plugin can be disabled or inactive. This query
  /// uses the committed profile, can read local resource files, and does not start or call the plugin.
  /// @param plugin_id Installed plugin identifier.
  /// @param locale Locale for titles, descriptions, and choice labels. Defaults to Locale::Default(). Missing
  /// translations use SDK fallback.
  /// @return The schema, committed values, and revision of the current activation, if active.
  /// @throws Error With NotFound if the plugin is absent, Closed after shutdown, or InvalidPackage if
  /// a resource reference cannot be resolved from the installed package.
  /// @see SetSettingsAsync(), PluginContext::Settings()
  SettingsSnapshot GetSettings(std::string_view plugin_id, const Locale& locale = Locale::Default()) const;

  /// @brief Validates and atomically replaces a plugin's saved setting overrides.
  ///
  /// Pass the full override map, with any reset keys omitted. A successful change publishes SettingsChanged.
  /// Saving is available while the plugin is disabled or a restart upgrade is staged. Active plugin instances
  /// continue using the snapshot captured at activation. To apply saved values, disable and re-enable the plugin
  /// or reopen the profile in a new host session.
  /// @param plugin_id Installed plugin identifier.
  /// @param expected_revision Revision returned by GetSettings() for the snapshot being edited.
  /// @param overrides Complete set of explicit values to persist.
  /// @return Lazy Task that completes after the profile commits. Once admitted, the save finishes if the wait is cancelled.
  /// @throws SettingsValidationError If any override violates the committed schema. The entire edit is rejected.
  /// @throws Error With SettingsChanged for a stale revision, Busy while applying an upgrade or uninstalling,
  /// NotFound for an absent plugin, Closed after shutdown, ReentrantCall from a host callback, Io on a failed
  /// profile write, or PayloadTooLarge if the edit would exceed the profile byte limit.
  Task<void> SetSettingsAsync(std::string_view plugin_id, std::string_view expected_revision, SettingValues overrides);

  /// @brief Queues future catalog and runtime notifications on the manager's application thread.
  ///
  /// Call on the owning application thread. Callbacks run serially outside internal locks. They can
  /// query the current catalog and diagnostics. The event reference is valid during the callback.
  /// Take an initial snapshot separately. Events recorded before subscription are not replayed.
  /// @param callback A nonempty handler for each new event. An exception from a handler ends that delivery.
  /// @return A subscription that cancels delivery when released. Shutdown cancels all pending deliveries.
  /// @throws Error With InvalidArgument for an empty handler or Closed after shutdown begins.
  /// @see Diagnostics(), ListPlugins(), ListExtensions()
  PluginEventSubscription SubscribeEvents(std::function<void(const PluginEvent&)> callback);

  /// @brief Reads the installed and runtime state, including the most recent recorded failure.
  ///
  /// The failure survives successful recovery until replaced, uninstall, or manager shutdown. It is kept
  /// in memory for the current manager session. This query does not activate the plugin or enter its IPC queue.
  /// @param plugin_id The installed package identifier.
  /// @return An owned snapshot, or std::nullopt if the plugin is not installed.
  /// @throws Error With Closed after shutdown begins.
  std::optional<PluginDiagnostics> Diagnostics(std::string_view plugin_id) const;

  /// @brief Lists candidates declared at a registered extension point without activating packages.
  ///
  /// Discovery returns the optional JSON text of each candidate's metadata. The loader checks the complete
  /// factory table against the host contracts when the package is first used.
  /// @tparam Interface Published interface with a Contract specialization.
  /// @param point Previously registered extension point.
  /// @return Candidates in plugin identifier order and manifest order within each available package.
  /// @throws Error With NotFound for an unregistered point or ContractMismatch for a different contract.
  /// @see ListPlugins()
  template<class Interface>
  std::vector<ExtensionInfo> ListExtensions(ExtensionPoint<Interface> point) const {
    return List(point.id, Contract<Interface>::Info);
  }

  /// @brief Synchronously creates a handle to a factory declared by the installed package snapshot.
  ///
  /// With generated bindings, instance creation is deferred until the first synchronous method call or
  /// until the first Task method is awaited. For an unmarked in-process interface, this function creates
  /// the instance immediately so operator->() can expose the implementation directly.
  /// Before activation, the loader checks every exported factory against the registered extension points.
  /// @tparam Interface Interface with contract metadata.
  /// @param point Previously registered extension point.
  /// @param candidate Factory selected from package inspection or a catalog query for this point.
  /// @param timeout Time budget for each managed call, from 1 ms through 24 hours, including time in the queue.
  /// An unmarked in-process interface runs under the caller's ordinary C++ lifetime and timing rules.
  /// @return A move-only handle exposing Interface through operator->.
  /// @throws Error With PackageChanged if the package digest differs, or NotFound, Disabled, or ContractMismatch
  /// if the factory is unavailable for this point. Also reports Busy during a package change,
  /// InvalidArgument for an invalid timeout, Closed after shutdown, or UnsupportedMode if a worker is unavailable
  /// for the approved mode. Unmarked interfaces can also report activation or construction failures here.
  template<class Interface>
  ExtensionHandle<Interface> CreateExtension(ExtensionPoint<Interface> point, const ExtensionInfo& candidate,
                                             std::chrono::milliseconds timeout = DefaultTimeout) {
    return ExtensionHandle<Interface>(Create(point.id, Contract<Interface>::Info, candidate.PluginId(),
                                             &candidate, timeout));
  }

  /// @brief Synchronously creates a handle to the sole factory from a plugin at this extension point.
  /// @tparam Interface Published interface with contract metadata.
  /// @param point Previously registered extension point.
  /// @param plugin_id Installed plugin that provides the factory.
  /// @param timeout Time budget for each managed call, including time in the queue.
  /// @return Move-only handle exposing Interface through operator->.
  /// @throws Error With Ambiguous if the enabled plugin provides several factories at this point. Use ListExtensions()
  /// to select one or CreateExtensions() to obtain them all. Other failures follow the candidate overload.
  template<class Interface>
  ExtensionHandle<Interface> CreateExtension(ExtensionPoint<Interface> point, std::string_view plugin_id,
                                             std::chrono::milliseconds timeout = DefaultTimeout) {
    return ExtensionHandle<Interface>(Create(point.id, Contract<Interface>::Info, plugin_id, nullptr, timeout));
  }

  /// @brief Synchronously creates one handle per available factory at a registered extension point.
  /// @tparam Interface Published interface with contract metadata.
  /// @param point Previously registered extension point.
  /// @param plugin_id Optional installed plugin identifier to filter by.
  /// @param timeout Time budget for each managed call, including time in the queue.
  /// @return Handles in plugin identifier order and manifest order within each package. An empty match
  /// returns an empty vector. Instance creation follows the same rules as CreateExtension().
  /// @throws Error If querying candidates or creating any handle fails. Already created handles are released.
  template<class Interface>
  std::vector<ExtensionHandle<Interface>> CreateExtensions(ExtensionPoint<Interface> point,
      std::optional<std::string_view> plugin_id = std::nullopt, std::chrono::milliseconds timeout = DefaultTimeout) {
    const auto candidates = List(point.id, Contract<Interface>::Info, plugin_id);
    std::vector<ExtensionHandle<Interface>> handles;
    handles.reserve(candidates.size());
    for (const auto& candidate : candidates) handles.push_back(CreateExtension(point, candidate, timeout));
    return handles;
  }

  /// @brief Synchronously awaits a HuxerUI Task from a non-application background thread.
  ///
  /// Posts and launches the Task on this manager's owning HuxerUI application task scope and blocks the calling
  /// background thread until completion, error, or cooperative cancellation via stop. Never call this from the
  /// HuxerUI application thread.
  /// @tparam T Result type of the Task (may be void).
  /// @param task Lazy HuxerUI Task to run on the application thread.
  /// @param stop Optional stop token to cooperatively cancel the launched Task.
  /// @return Value yielded by the Task.
  /// @throws Error With ReentrantCall if called on the HuxerUI application thread, Cancelled if cancelled,
  /// or Closed if the application task scope closes before completion.
  template<class T>
  T SyncWait(Task<T> task, std::stop_token stop = {}) const;

private:
  TaskScope CallbackTaskScope() const;
  std::thread::id ApplicationThread() const noexcept;
  void Register(std::string_view point, ContractInfo contract, bool remote);
  void Provide(ContractInfo contract, std::shared_ptr<void> implementation, detail::ServiceDispatch dispatch);
  std::vector<ExtensionInfo> List(std::string_view point, ContractInfo contract,
                                  std::optional<std::string_view> plugin_id = std::nullopt) const;
  struct Impl;
  static Task<void> ShutdownManager(std::shared_ptr<Impl> impl);
  std::shared_ptr<detail::ExtensionTarget> Create(std::string_view point, ContractInfo contract,
      std::string_view plugin_id, const ExtensionInfo* candidate, std::chrono::milliseconds timeout);

  // A pending task can retain the implementation until its transport work finishes.
  std::shared_ptr<Impl> impl_;
};

namespace detail {

inline bool IsOnHuxerUiApplicationThread() noexcept {
  try {
    (void)UseApplicationTaskScope();
    return true;
  } catch (...) {
    return false;
  }
}

template<class T>
T SyncWaitImpl(TaskScope scope, Task<T> task, std::stop_token stop,
               std::optional<std::thread::id> known_app_thread = std::nullopt) {
  const bool on_app_thread = known_app_thread
      ? (std::this_thread::get_id() == *known_app_thread)
      : IsOnHuxerUiApplicationThread();
  if (on_app_thread) {
    throw Error(ErrorCode::ReentrantCall, "SyncWait cannot be called on the HuxerUI application thread");
  }
  if (stop.stop_requested()) throw Error(ErrorCode::Cancelled, "The operation was cancelled");
  struct State {
    std::mutex mutex;
    std::condition_variable ready;
    TaskHandle handle;
    bool launched = false;
    bool cancel_requested = false;
    bool done = false;
    std::exception_ptr error;
    std::conditional_t<std::is_void_v<T>, bool, std::optional<T>> value{};

    void FailIfPending(ErrorCode code, const char* message) noexcept {
      std::lock_guard lock(mutex);
      if (!done) {
        error = std::make_exception_ptr(Error(code, message));
        done = true;
        ready.notify_one();
      }
    }
  };
  auto state = std::make_shared<State>();
  struct DropGuard {
    DropGuard(std::shared_ptr<State> s, std::stop_token t) : state(std::move(s)), stop(std::move(t)) {}
    DropGuard(const DropGuard&) = delete;
    DropGuard& operator=(const DropGuard&) = delete;
    std::shared_ptr<State> state;
    std::stop_token stop;
    ~DropGuard() {
      if (state) {
        const bool cancelled = stop.stop_requested();
        state->FailIfPending(cancelled ? ErrorCode::Cancelled : ErrorCode::Closed,
                             cancelled ? "The operation was cancelled" : "The task scope closed");
      }
    }
  };
  auto post_guard = std::make_shared<DropGuard>(state, stop);
  auto task_box = std::make_shared<Task<T>>(std::move(task));
  std::stop_callback cancel_watch(stop, [scope, state] {
    bool launched = false;
    TaskHandle handle;
    {
      std::lock_guard lock(state->mutex);
      state->cancel_requested = true;
      launched = state->launched;
      if (launched) handle = state->handle;
    }
    if (launched) {
      try {
        scope.Post([handle] { handle.Cancel(); });
      } catch (...) {
      }
    }
  });
  try {
    scope.Post([scope, post_guard = std::move(post_guard), task_box = std::move(task_box)]() mutable {
      auto state = std::exchange(post_guard->state, {});
      auto stop = post_guard->stop;
      {
        std::lock_guard lock(state->mutex);
        if (state->cancel_requested || stop.stop_requested()) {
          state->error = std::make_exception_ptr(Error(ErrorCode::Cancelled, "The operation was cancelled"));
          state->done = true;
          state->ready.notify_one();
          return;
        }
      }
      auto coro_guard = std::make_shared<DropGuard>(state, stop);
      try {
        auto handle = scope.Launch([coro_guard = std::move(coro_guard),
                                    task = std::move(*task_box)]() mutable -> Task<void> {
          auto state = coro_guard->state;
          try {
            if constexpr (std::is_void_v<T>) {
              co_await std::move(task);
            } else {
              auto result = co_await std::move(task);
              std::lock_guard lock(state->mutex);
              state->value.emplace(std::move(result));
            }
          } catch (...) {
            std::lock_guard lock(state->mutex);
            state->error = std::current_exception();
          }
          {
            std::lock_guard lock(state->mutex);
            state->done = true;
          }
          coro_guard->state.reset();
          state->ready.notify_one();
        });
        bool cancel_now = false;
        {
          std::lock_guard lock(state->mutex);
          state->handle = handle;
          state->launched = true;
          cancel_now = state->cancel_requested || stop.stop_requested();
        }
        if (cancel_now) handle.Cancel();
      } catch (...) {
        std::lock_guard lock(state->mutex);
        if (!state->done) {
          state->error = std::current_exception();
          state->done = true;
          state->ready.notify_one();
        }
      }
    });
  } catch (...) {
    throw Error(ErrorCode::Closed, "The task scope is closed");
  }
  std::unique_lock lock(state->mutex);
  state->ready.wait(lock, [&] { return state->done; });
  if (state->error) std::rethrow_exception(state->error);
  if constexpr (!std::is_void_v<T>) return std::move(*state->value);
}

} // namespace detail

/// @brief Synchronously awaits a HuxerUI Task from a non-application background thread.
///
/// Launches the Task on the supplied application TaskScope and blocks the calling background thread until completion,
/// error, or cooperative cancellation via stop. Never call this from the HuxerUI application thread.
/// @tparam T Result type of the Task (may be void).
/// @param scope Live HuxerUI application TaskScope.
/// @param task Lazy HuxerUI Task to run.
/// @param stop Optional stop token to cooperatively cancel the launched Task.
/// @return Value yielded by the Task.
/// @throws Error With ReentrantCall if called on the HuxerUI application thread, Cancelled if cancelled,
/// or Closed if the task scope closes before completion.
template<class T>
T SyncWait(TaskScope scope, Task<T> task, std::stop_token stop = {}) {
  return detail::SyncWaitImpl<T>(std::move(scope), std::move(task), std::move(stop));
}

template<class T>
T PluginManager::SyncWait(Task<T> task, std::stop_token stop) const {
  return detail::SyncWaitImpl<T>(CallbackTaskScope(), std::move(task), std::move(stop), ApplicationThread());
}

} // namespace huxerui::pluginkit

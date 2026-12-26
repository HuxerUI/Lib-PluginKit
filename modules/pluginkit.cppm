// Hand-maintained module interface (`cpp_modules_gen = false`).
//
// Excludes `<huxerui/pluginkit/detail/remote_view.h>`, which depends on the optional
// HuxerUI::RemoteRender library. Platform-specific exports follow the public header.

module;

#include <typeinfo>
#include <huxerui/pluginkit.h>
#include <huxerui/pluginkit/contract.h>
#include <huxerui/pluginkit/detail/abi.h>
#include <huxerui/pluginkit/detail/extension.h>
#include <huxerui/pluginkit/detail/invocation.h>
#include <huxerui/pluginkit/detail/platform.h>
#include <huxerui/pluginkit/detail/streams.h>
#include <huxerui/pluginkit/detail/subscription.h>
#include <huxerui/pluginkit/detail/wire.h>
#include <huxerui/pluginkit/plugin.h>

export module huxerui.pluginkit;

export import huxerui;
export import huxerui.pluginkit.macros;

export namespace huxerui::pluginkit {
    using huxerui::pluginkit::BindExtension;
#if !HPK_PLATFORM_IOS
    using huxerui::pluginkit::BundledOptions;
    using huxerui::pluginkit::BundledResult;
    using huxerui::pluginkit::BundledStatus;
#endif
    using huxerui::pluginkit::Contract;
    using huxerui::pluginkit::ContractInfo;
    using huxerui::pluginkit::DefaultTimeout;
    using huxerui::pluginkit::Error;
    using huxerui::pluginkit::ErrorCode;
    using huxerui::pluginkit::ErrorName;
    using huxerui::pluginkit::ExecutionMode;
    using huxerui::pluginkit::ExtensionHandle;
    using huxerui::pluginkit::ExtensionInfo;
    using huxerui::pluginkit::ExtensionPoint;
    using huxerui::pluginkit::GetInvocationStopToken;
    using huxerui::pluginkit::GetService;
    using huxerui::pluginkit::InstallOptions;
    using huxerui::pluginkit::ManifestText;
    using huxerui::pluginkit::MaxPayload;
    using huxerui::pluginkit::PackageApproval;
    using huxerui::pluginkit::PackageDisplayInfo;
    using huxerui::pluginkit::PackageInfo;
    using huxerui::pluginkit::PackageInspection;
    using huxerui::pluginkit::PackageVerification;
    using huxerui::pluginkit::PackageVerificationSource;
    using huxerui::pluginkit::PackageVerifier;
    using huxerui::pluginkit::PendingChangeResult;
    using huxerui::pluginkit::PluginCatalogChange;
    using huxerui::pluginkit::PluginContext;
    using huxerui::pluginkit::PluginDataPolicy;
    using huxerui::pluginkit::PluginDiagnostics;
    using huxerui::pluginkit::PluginEvent;
    using huxerui::pluginkit::PluginEventKind;
    using huxerui::pluginkit::PluginEventSubscription;
    using huxerui::pluginkit::PluginFailure;
    using huxerui::pluginkit::PluginFailureStage;
    using huxerui::pluginkit::PluginIdentity;
    using huxerui::pluginkit::PluginInfo;
    using huxerui::pluginkit::PluginManager;
    using huxerui::pluginkit::PluginOrigin;
    using huxerui::pluginkit::PluginRuntimeState;
    using huxerui::pluginkit::PluginStopReason;
    using huxerui::pluginkit::RunInvocationWorker;
    using huxerui::pluginkit::RuntimeDesc;
    using huxerui::pluginkit::ServiceHandle;
    using huxerui::pluginkit::SettingDefinition;
    using huxerui::pluginkit::SettingIssue;
    using huxerui::pluginkit::SettingIssueKind;
    using huxerui::pluginkit::SettingOption;
    using huxerui::pluginkit::SettingType;
    using huxerui::pluginkit::SettingValue;
    using huxerui::pluginkit::SettingValues;
    using huxerui::pluginkit::SettingsSnapshot;
    using huxerui::pluginkit::SettingsValidationError;
    using huxerui::pluginkit::Subscription;
    using huxerui::pluginkit::SubscriptionContext;
    using huxerui::pluginkit::SyncWait;
#if HPK_PLATFORM_IOS
    using huxerui::pluginkit::SystemExtensionCandidate;
#endif
    using huxerui::pluginkit::UninstallStatus;
    using huxerui::pluginkit::UpgradeApproval;
    using huxerui::pluginkit::UpgradeStatus;
    using huxerui::pluginkit::WireCodec;
}

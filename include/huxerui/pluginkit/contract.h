#pragma once

/// @file
/// @brief Contract declarations and errors shared by the host and independently built plugins.

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

/// @brief Marks an interface for SDK generation in both execution modes.
///
/// Place it on the class definition, as in `class HPK_REMOTE Importer`. Declare a public virtual
/// destructor and public pure virtual operations with unique names. Operations may return a synchronous
/// value, void, HuxerUI Task<T>, HuxerUI View (by value on a synchronous extension method), or
/// Task<Subscription<T>> (headless asynchronous subscription). Pass arguments to Task methods by value.
/// Synchronous methods can also borrow supported ordinary values by const reference for the duration of the call.
///
/// Built-in wire values include bool, fixed-width integers (std::int8_t through std::uint64_t), float, double,
/// UTF-8 std::string, huxerui::Bytes, std::monostate, scoped fixed-width enum class types, std::vector<T>,
/// std::optional<T>, std::array<T, N>, std::pair<A, B>, std::tuple<Ts...>, std::map<K, V>, std::unordered_map<K, V>,
/// std::variant<Ts...>, aggregate structs (with public fields and optional non-virtual helpers / operator== /
/// nested structs and enums), and custom types with WireCodec<T>.
///
/// Declare ordinary values and invocation endpoints in any order. Synchronous methods take InputStream, OutputStream,
/// optional std::stop_token (on extension interfaces), and may also borrow std::string_view,
/// std::span<const std::byte>, or const T& for the duration of the call. Task and View methods take AsyncInputStream
/// and AsyncOutputStream and can also accept std::shared_ptr<T> to an HPK_REMOTE interface with Task operations.
/// A null pointer omits that callback.
/// For ordinary calls, each stream or callback is granted for the invocation that receives it; access expires
/// at completion or cancellation, and every supplied output stream must be closed before returning.
///
/// For View and Subscription<T> methods, granted receivers, streams, and authorized host services remain valid
/// for the lifetime of that retained scope and expire immediately when the scope closes, the handle is released,
/// or the package stops (in both execution modes).
///
/// Leave operations able to throw so the binding can report failures. The generated identity uses
/// the qualified C++ name and version 1. The macro expands to an annotation only during SDK generation.
/// @see HPK_REMOTE_CONTRACT, HPK_CONCURRENT, Subscription
#if defined(HPK_GENERATOR)
#define HPK_REMOTE [[clang::annotate("hpk.remote")]]
#else
#define HPK_REMOTE
#endif

/// @brief Marks a remote interface with an explicit contract identity.
/// @param id String literal containing a stable contract ID in manifest identifier syntax.
/// @param version Positive decimal integer literal for this contract's version.
/// @see HPK_REMOTE
#if defined(HPK_GENERATOR)
#define HPK_REMOTE_CONTRACT(id, version) HPK_REMOTE [[clang::annotate("hpk.contract:" id ":" #version)]]
#else
#define HPK_REMOTE_CONTRACT(id, version)
#endif

/// @brief Marks a remote interface or extension method as safe for concurrent in-flight calls on one ExtensionHandle.
///
/// By default, calls on different ExtensionHandle instances run concurrently while calls on the same handle
/// are serialized. Place HPK_CONCURRENT on an HPK_REMOTE class definition to allow concurrent calls across all
/// its non-View extension methods, or on an individual Task or synchronous extension method declaration.
/// Concurrent synchronous methods may run concurrently from background threads in both execution modes.
#if defined(HPK_GENERATOR)
#define HPK_CONCURRENT [[clang::annotate("hpk.concurrent")]]
#else
#define HPK_CONCURRENT
#endif

namespace huxerui::pluginkit {

/// @brief Identity of one plugin package snapshot.
struct PluginIdentity {
  /// Plugin identifier from the manifest.
  std::string id;
  /// Plugin release version from the manifest.
  std::string version;
  /// SHA-256 digest of the package snapshot.
  std::string digest;
};

/// @brief A plugin setting value. An enumeration uses its declared UTF-8 string value.
using SettingValue = std::variant<bool, std::int64_t, std::string>;

/// @brief Setting values indexed by their stable manifest keys.
using SettingValues = std::map<std::string, SettingValue, std::less<>>;

/// @brief Exact identity of a generated contract.
///
/// String views borrow their underlying storage. Generated bindings use static storage for both strings.
struct ContractInfo {
  /// Stable contract identifier.
  std::string_view id;
  /// Positive contract version. A generated contract defaults to version 1.
  std::uint32_t version;
  /// Lowercase SHA-256 of the generated contract schema.
  std::string_view fingerprint;

  /// @brief Compares contract identifiers, versions, and fingerprints.
  /// @return True when all three values match.
  bool operator==(const ContractInfo&) const = default;
};

/// @brief Describes the contract published by a C++ interface.
///
/// For an HPK_REMOTE interface, hpk gen supplies the exact identity, typed adapter, and worker dispatch.
/// For an interface used only in process, define a specialization with `static constexpr ContractInfo Info`.
/// @tparam Interface Published C++ interface.
template<class Interface>
struct Contract;

/// @brief Associates a typed contract with an extension point registered by the host.
/// @tparam Interface Interface accepted by the point's contributions.
template<class Interface>
struct ExtensionPoint {
  /// Extension point identifier used in plugin manifests. Use up to 128 lowercase ASCII letters, digits, dots,
  /// underscores, or hyphens, starting with a letter or digit.
  std::string_view id;
};

/// @brief Move-only handle to a plugin instance in either execution mode.
/// @tparam Interface Interface exposed by the handle.
/// @see PluginManager::CreateExtension()
template<class Interface>
class ExtensionHandle;

/// @brief Typed handle for calling a host service from a plugin invocation, mounted view, or headless subscription.
/// @tparam Interface Published service interface with a Contract specialization.
/// @see GetService()
template<class Interface>
class ServiceHandle;

/// @brief Revocable handle for a headless asynchronous subscription returned by an extension method.
/// @tparam T Optional handshake value returned when the subscription opens, or void.
/// @see SubscriptionContext
template<class T = void>
class Subscription;

/// @brief Plugin-side context passed to a headless Subscription runner or setup callback.
/// @see Subscription
class SubscriptionContext;

/// @brief Maps an application value to a supported wire value for IPC.
/// @tparam T Owning value type used in a published contract.
///
/// Specialize in the shared contract SDK. Declare a WireType alias, static WireType Encode(const T&),
/// and static T Decode(WireType). Encode and Decode preserve the value's meaning. Decode constructs
/// an independent value and reports an invalid representation by throwing. PluginKit encodes the
/// representation with its bounded CBOR implementation. In-process calls use T directly.
template<class T>
struct WireCodec;

/// @brief Machine-readable reason for a failed PluginKit operation.
enum class ErrorCode : std::uint32_t {
  /// The caller supplied an invalid argument.
  InvalidArgument = 1,
  /// A filesystem or system operation failed.
  Io,
  /// Another manager owns the profile lock.
  ProfileBusy,
  /// The manifest or plugin library could not be accepted.
  InvalidPackage,
  /// The source package no longer matches the approved digest.
  ApprovalMismatch,
  /// The installed package could not be verified against its catalog entry.
  PackageChanged,
  /// A package is already installed under this identifier with a different digest or approval.
  AlreadyInstalled,
  /// The requested plugin, extension point, or contribution was not found.
  NotFound,
  /// The requested plugin is disabled.
  Disabled,
  /// The registered contract, manifest, or exported descriptor did not match.
  ContractMismatch,
  /// The manager, extension instance, mounted view, subscription, or plugin activation is closed.
  Closed,
  /// A managed call exhausted its time budget, including time in the queue.
  DeadlineExceeded,
  /// The worker process or its transport became unavailable.
  WorkerExited,
  /// A frame or encoded payload violated the worker protocol or contract.
  Protocol,
  /// Plugin code reported a failure.
  PluginFailed,
  /// A byte or item limit was exceeded.
  PayloadTooLarge,
  /// The installed package was not authorized to call the requested host service.
  ServiceDenied,
  /// The host service cannot be used from the current invocation, view, or subscription.
  ServiceUnavailable,
  /// An active host service or receiver callback blocked a manager or worker operation.
  ReentrantCall,
  /// The caller cancelled the operation.
  Cancelled,
  /// The receiver no longer belongs to an active invocation, view mount, or subscription.
  ReceiverClosed,
  /// The selected execution mode is unavailable for this package or contract.
  UnsupportedMode,
  /// A synchronous call attempted a host callback that requires an asynchronous call or an in-process caller.
  CallbackUnavailable,
  /// A synchronous call entered a busy handle, a concurrency or scope callback quota was reached, or a package repair requires an inactive plugin.
  Busy,
  /// The plugin provides several factories at the requested extension point.
  Ambiguous,
  /// The settings revision supplied by the host is no longer current.
  SettingsChanged,
  /// The host's package verifier rejected the prepared snapshot.
  PackageRejected,
  /// The host manages this bundled package. Ordinary installation, upgrade and removal are unavailable.
  BundledPlugin,
};

/// @brief A PluginKit failure with an error code and a human-readable diagnostic.
///
/// Use Code() for application decisions and what() for diagnostics.
class Error : public std::runtime_error {
public:
  /// @brief Creates a PluginKit exception.
  /// @param code Category returned by Code().
  /// @param message Null-terminated diagnostic text copied into the exception.
  Error(ErrorCode code, const char* message) : std::runtime_error(message), code_(code) {}
  /// @brief Creates a PluginKit exception from a string.
  /// @param code Category returned by Code().
  /// @param message Diagnostic text copied into the exception.
  Error(ErrorCode code, const std::string& message) : std::runtime_error(message), code_(code) {}

  /// @brief Reads the failure category.
  /// @return The code supplied when constructing the exception.
  ErrorCode Code() const noexcept { return code_; }

private:
  ErrorCode code_;
};

/// @brief Resolves an error code to its diagnostic identifier.
/// @param code PluginKit error code.
/// @return A view of a static lowercase identifier, or "unknown" for an unrecognized value.
std::string_view ErrorName(ErrorCode code) noexcept;

} // namespace huxerui::pluginkit

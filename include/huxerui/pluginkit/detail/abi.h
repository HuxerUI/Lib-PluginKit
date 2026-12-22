#pragma once

/// @file
/// @brief Entry points shared by plugin libraries, in-process hosts, and workers.
///
/// The loader resolves pluginkit_query_v1 and checks the descriptor size, ABI version, factory table,
/// and execution mode before activation. In-process loading also checks the C++ and HuxerUI
/// application identities before using native interface pointers.

#include <huxerui/pluginkit/detail/platform.h>

#include <stdint.h>

/// @brief Calling convention used by the exported query and all ABI callbacks.
#if defined(_WIN32) && defined(_M_X64)
#define HPK_CALL __cdecl
#elif defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__)) && !defined(__ILP32__)
#define HPK_CALL
#elif defined(__APPLE__) && (TARGET_OS_OSX || HPK_PLATFORM_IOS) && \
    (defined(__x86_64__) || defined(__aarch64__) || defined(__arm64__))
#define HPK_CALL
#else
#error PluginKit ABI v1 requires Windows x64, Linux x86_64/aarch64, macOS x86_64/arm64, Android arm64-v8a/x86_64, or iOS arm64.
#endif

/// @brief Descriptor version expected by the host and worker loaders.
#define HPK_ABI_VERSION 1u

/// @brief Maximum size in bytes of an encoded request or response.
#define HPK_MAX_PAYLOAD (8u * 1024u * 1024u)

/// @brief Maximum size of a data chunk in an invocation stream exchange.
#define HPK_MAX_STREAM_CHUNK (1024u * 1024u)

/// @brief Maximum number of factories published by one plugin library.
#define HPK_MAX_EXTENSIONS 256u

/// @brief Maximum number of concurrent invocations per active worker package.
#define HPK_MAX_CONCURRENT_CALLS 64u

/// @brief Maximum number of concurrent retained scopes (Views and Subscriptions) per active package.
#define HPK_MAX_SCOPES 256u

/// @brief Maximum number of concurrent reverse host callbacks per worker package.
#define HPK_MAX_CALLBACKS 64u

/// @brief Maximum number of concurrent reverse host callbacks per retained scope.
#define HPK_MAX_SCOPE_CALLBACKS 4u

/// @brief Flag for native C++ calls in the host application.
#define HPK_IN_PROCESS 1u
/// @brief Flag for encoded calls in a separate worker process.
#define HPK_WORKER_PROCESS 2u

#ifdef __cplusplus
extern "C" {
#endif

/// @brief Status returned by plugin lifecycle and operation callbacks.
enum hpk_status_v1 {
  /// The callback completed successfully.
  HPK_OK = 0,
  /// The operation or encoded request did not match the contract.
  HPK_INVALID_REQUEST = 1,
  /// Plugin code failed during a lifecycle callback, instance creation, or invocation.
  HPK_PLUGIN_FAILED = 2,
  /// The encoded request or response exceeds a size limit.
  HPK_PAYLOAD_TOO_LARGE = 3,
  /// A plugin request for a host service was denied.
  HPK_SERVICE_DENIED = 4,
  /// A host service is unavailable in the current call context.
  HPK_SERVICE_UNAVAILABLE = 5,
  /// A host callback attempted to reenter PluginKit.
  HPK_REENTRANT_CALL = 6,
  /// The receiver no longer belongs to the current call.
  HPK_RECEIVER_CLOSED = 7,
  /// The host and plugin contracts differ.
  HPK_CONTRACT_MISMATCH = 8,
  /// The plugin invocation or activation is closing.
  HPK_CLOSED = 9,
  /// The current call cannot issue the requested host callback.
  HPK_CALLBACK_UNAVAILABLE = 10,
  /// The plugin has active work that prevents the requested operation.
  HPK_BUSY = 11,
  /// An input or output operation failed.
  HPK_IO = 12,
  /// The invocation was cooperatively cancelled.
  HPK_CANCELLED = 13,
};

/// @brief Operations on the sequential stream slots.
enum hpk_stream_operation_v1 {
  HPK_READ_STREAM = 1,
  HPK_WRITE_STREAM = 2,
  HPK_CLOSE_STREAM = 3,
};

/// @brief Borrowed response bytes owned by the side delivering the completion.
typedef struct hpk_buffer_v1 {
  /// Read-only view of the encoded response.
  const uint8_t* data;
  /// Number of bytes at data.
  uint32_t size;
} hpk_buffer_v1;

/// @brief Completion with a buffer borrowed for the duration of the callback.
/// @param user Completion state supplied when starting the call.
/// @param status Status in the domain of the initiating entry point.
/// @param result Borrowed encoded result or diagnostic. The buffer can be empty.
typedef void (HPK_CALL *hpk_complete_v1)(void* user, uint32_t status, hpk_buffer_v1 result);

/// @brief Dispatches a host-initiated stream operation back into a plugin-owned async stream passed to a host service.
/// @param user Opaque stream grant state borrowed until the enclosing host service call completes.
/// @param slot One-based stream parameter slot in the host service operation.
/// @param operation Operation from hpk_stream_operation_v1 (read, write, or close).
/// @param maximum_bytes Maximum read length in bytes, or zero for write and close.
/// @param payload Write chunk borrowed until this function returns. Empty for read and close.
/// @param complete Reports raw read bytes or empty acknowledgement; on I/O failure status is 1 + IoErrorCode.
/// @param complete_user Completion state transferred to complete on HPK_OK.
/// @return HPK_OK on admission or an error from hpk_status_v1.
typedef int32_t (HPK_CALL *hpk_stream_dispatch_v1)(void* user, uint32_t slot, uint32_t operation,
    uint32_t maximum_bytes, hpk_buffer_v1 payload, hpk_complete_v1 complete, void* complete_user);

/// @brief Worker callbacks exposed to the plugin during an invocation or retained scope.
typedef struct hpk_host_v1 {
  /// Size of this descriptor in bytes.
  uint32_t struct_size;

  /// @brief Queues a host service or receiver call on the host application thread.
  /// @param token Active invocation token passed to invoke or retained scope token returned by retain_scope.
  /// @param receiver Receiver parameter position, or zero to use a registered host service.
  /// @param service_id Null-terminated callback contract ID.
  /// @param version Callback contract version.
  /// @param fingerprint Null-terminated callback contract fingerprint.
  /// @param operation Operation number in the callback contract.
  /// @param data Encoded request bytes borrowed until this function returns.
  /// @param size Request length in bytes.
  /// @param stream_dispatch Optional handler for host-initiated operations on streams granted to a host service.
  /// @param stream_user Opaque state borrowed by stream_dispatch until complete runs.
  /// @param complete Receives the response or optional diagnostic on the worker's transport thread.
  /// @param user Completion state transferred on success.
  /// @return Zero on admission or a PluginKit ErrorCode. An admitted call completes once while the worker is running.
  uint32_t (HPK_CALL *call)(uint64_t token, uint32_t receiver, const char* service_id, uint32_t version,
                           const char* fingerprint, uint32_t operation, const uint8_t* data,
                           uint32_t size, hpk_stream_dispatch_v1 stream_dispatch, void* stream_user,
                           hpk_complete_v1 complete, void* user);

  /// @brief Queues a stream operation on the worker's transport.
  /// @param token Active invocation or retained scope token that owns the stream grants.
  /// @param slot Input or output slot supplied to the operation.
  /// @param operation Read, write, or close.
  /// @param maximum_bytes Maximum read length, or zero for write and close.
  /// @param payload Write chunk copied before this function returns. Empty for read and close.
  /// @param complete Reports success with raw read bytes or an empty acknowledgement. On I/O failure the status
  /// is one plus the SDK IoErrorCode and the buffer holds a UTF-8 diagnostic.
  /// @param user Completion state transferred on successful admission.
  /// @return Zero on admission or a PluginKit ErrorCode.
  uint32_t (HPK_CALL *stream)(uint64_t token, uint32_t slot, uint32_t operation, uint32_t maximum_bytes,
                             hpk_buffer_v1 payload, hpk_complete_v1 complete, void* user);

  /// @brief Retains a View mount or headless Subscription on the current instance and binds its callbacks.
  /// @param invocation Token for the active worker call that opens the scope.
  /// @param scope_id Scope ID assigned by the host for this View mount or Subscription.
  /// @param state Opaque scope state transferred to the worker on success.
  /// @param close Closes and destroys the retained state on the application thread when released.
  /// @param is_open Returns nonzero while the scope can still use its callbacks.
  /// @param scope_token Receives the worker token accepted by call, stream, and end_scope while open.
  /// @return Zero on transfer or a PluginKit ErrorCode. On failure the caller retains state.
  uint32_t (HPK_CALL *retain_scope)(uint64_t invocation, uint32_t scope_id, void* state,
                                   void (HPK_CALL *close)(void*), int32_t (HPK_CALL *is_open)(const void*),
                                   uint64_t* scope_token);

  /// @brief Notifies the worker and host that a retained scope ended voluntarily on the plugin side.
  /// @param scope_token Token returned by retain_scope.
  /// @param error_code Zero for normal completion, or a PluginKit ErrorCode.
  /// @param diagnostic Optional UTF-8 diagnostic message borrowed until this function returns.
  void (HPK_CALL *end_scope)(uint64_t scope_token, uint32_t error_code, hpk_buffer_v1 diagnostic);
} hpk_host_v1;

/// @brief Host-verified identity, directories, and settings borrowed for the activation callback.
typedef struct hpk_plugin_context_v1 {
  /// Null-terminated plugin ID from the approved manifest.
  const char* id;
  /// Null-terminated plugin release version from the approved manifest.
  const char* version;
  /// Null-terminated lowercase SHA-256 of the approved package snapshot.
  const char* digest;
  /// Null-terminated UTF-8 path of the installed package directory.
  const char* bundle_directory;
  /// Null-terminated UTF-8 path of the writable plugin data directory.
  const char* data_directory;
  /// Encoded effective settings. The plugin copies them into its context before the callback returns.
  hpk_buffer_v1 settings;
} hpk_plugin_context_v1;

/// @brief Factory and call bindings for one implementation of an extension point.
///
/// Keep the entry and its strings valid while the library is loaded. Entries for the same point appear in
/// manifest order. The host checks the exact identity of each entry before activating the package.
typedef struct hpk_extension_v1 {
  /// Identifier of the registered extension point in UTF-8.
  const char* point;
  /// Length of the extension point identifier in bytes.
  uint32_t point_size;
  /// Null-terminated contract identifier.
  const char* contract_id;
  /// Declared contract version.
  uint32_t contract_version;
  /// Null-terminated lowercase SHA-256 of the generated schema.
  const char* contract_fingerprint;

  /// @brief Creates a plugin-owned instance.
  /// @param activation Token from the successful activate callback.
  /// @param[out] instance Pointer to the published C++ interface, adjusted by the plugin, or null on failure.
  /// @return HPK_OK with a valid instance or an error from hpk_status_v1.
  int32_t (HPK_CALL *create)(const void* activation, void** instance);

  /// @brief Starts a generated operation on the worker's application thread.
  /// Required for HPK_WORKER_PROCESS.
  /// @param instance Instance created by create.
  /// @param host Borrowed worker callbacks for this invocation.
  /// @param invocation Worker-assigned ID that identifies this call.
  /// @param scope_id Non-zero host-assigned scope ID when opening a View or Subscription, or zero otherwise.
  /// @param operation Operation number from the generated contract.
  /// @param data Encoded request bytes borrowed until this function returns.
  /// @param size Length of the request in bytes.
  /// @param complete Reports the final hpk_status_v1 and result on the application thread after admission.
  /// @param user Completion state borrowed from the worker until completion.
  /// @param[out] call_handle Optional plugin-owned cancellation handle released via release_invocation.
  /// @return HPK_OK on admission or an error from hpk_status_v1. A rejected call has no completion callback.
  int32_t (HPK_CALL *invoke)(void* instance, const hpk_host_v1* host, uint64_t invocation, uint32_t scope_id,
                            uint32_t operation, const uint8_t* data, uint32_t size,
                            hpk_complete_v1 complete, void* user, void** call_handle);

  /// @brief Destroys an instance allocated by this factory.
  /// @param instance Instance returned by create.
  void (HPK_CALL *close)(void* instance);
} hpk_extension_v1;

/// @brief Package-wide activation callbacks and all factories exported by one plugin library.
///
/// Keep this descriptor, its strings, and the factory table valid while the library is loaded.
/// Lifecycle callbacks run on the loading process's application thread. Report failures from
/// status-returning callbacks with hpk_status_v1.
typedef struct hpk_plugin_v1 {
  /// Size of this descriptor in bytes.
  uint32_t struct_size;
  /// PluginKit ABI version.
  uint32_t abi_version;
  /// Size of the activation context required by this descriptor.
  uint32_t activation_context_size;
  /// Bitmask of supported execution modes. See HPK_IN_PROCESS and HPK_WORKER_PROCESS.
  uint32_t execution_modes;
  /// Shared HuxerUI and C++ build identity, checked in-process and in both Android execution modes.
  const char* cpp_abi;
  /// Number of entries in extensions, from one through HPK_MAX_EXTENSIONS.
  uint32_t extension_count;
  /// Read-only factory table owned by the library.
  const hpk_extension_v1* extensions;

  /// @brief Identifies the active HuxerUI application seen by the plugin on this thread.
  /// @return Borrowed opaque application address or null when no application is active. The host compares
  /// this value with its own application address before making in-process calls.
  const void* (HPK_CALL *runtime_identity)(void);

  /// @brief Initializes one plugin activation before creating any instances.
  /// @param context Host-supplied values valid for the duration of the callback.
  /// @param[out] activation Plugin-owned token shared by all factories. Set it to null on failure.
  /// @return HPK_OK with a valid token or an error from hpk_status_v1.
  int32_t (HPK_CALL *activate)(const hpk_plugin_context_v1* context, void** activation);

  /// @brief Releases the activation after all instances have been destroyed.
  /// @param activation Token returned by activate. Release it even if cleanup reports failure.
  /// @return HPK_OK or an error from hpk_status_v1.
  int32_t (HPK_CALL *deactivate)(void* activation);

  /// @brief Sets the plugin library's thread-local context for a synchronous in-process call.
  /// @param context Borrowed C++ invocation context valid until the previous value is restored. Pass null to clear it.
  /// @return Previous context. Restore it on the same application thread when the call exits.
  const void* (HPK_CALL *set_invocation)(const void* context);

  /// @brief Registers an in-process invocation in the plugin library for the owning HuxerUI Task execution.
  /// @param context Borrowed C++ invocation context valid until detach_invocation is called.
  /// @return Plugin-owned registration to pass to detach_invocation on the same application thread.
  void* (HPK_CALL *attach_invocation)(const void* context);

  /// @brief Removes the invocation registration and releases its token.
  /// @param registration Token returned by attach_invocation. Remove it before destroying the borrowed context.
  void (HPK_CALL *detach_invocation)(void* registration);

  /// @brief Requests cooperative cancellation of an admitted worker invocation on the application thread.
  /// @param call_handle Handle returned by invoke. Must remain valid until release_invocation is called.
  void (HPK_CALL *cancel_invocation)(void* call_handle);

  /// @brief Releases a cancellation handle returned by invoke.
  /// @param call_handle Handle returned by invoke, or null.
  void (HPK_CALL *release_invocation)(void* call_handle);
} hpk_plugin_v1;

/// @brief Signature of the pluginkit_query_v1 symbol exported by the plugin library.
/// @return Borrowed descriptor valid until the library is unloaded.
typedef const hpk_plugin_v1* (HPK_CALL *hpk_query_v1)(void);

#ifdef __cplusplus
}
#endif

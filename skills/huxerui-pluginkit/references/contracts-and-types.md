# Extension points and wire types

## Define the point in the host SDK

Use `<huxerui/pluginkit/contract.h>` and the headers for the types in each signature. The host chooses a stable point ID. The plugin declares the same ID in `extensions[].point` and passes the typed point to `BindExtension`.

```cpp
namespace engine_sdk {
class HPK_REMOTE Engine {
public:
  virtual ~Engine() = default;
  virtual std::string Name() const = 0;
  virtual huxerui::Task<std::string> Analyze(std::string source) = 0;
};

inline constexpr huxerui::pluginkit::ExtensionPoint<Engine> Engines{"example.engines"};
}
```

For in-process-only C++ signatures, omit the marker and specialize `huxerui::pluginkit::Contract<T>` in the SDK with `static constexpr ContractInfo Info`. Share a stable contract ID, positive version and 64-character lowercase hex fingerprint. Keep a virtual destructor and update the identity when the ABI changes. This interface needs no IPC codecs.

For worker or mixed execution, publish the marked SDK headers with [hpk_add_sdk](build-pack-troubleshoot.md#publish-the-host-sdk).

- `HPK_REMOTE` derives the ID `cpp.<sha256(qualified_name)>` and defaults to version 1. `class HPK_REMOTE_CONTRACT("my.stable-id", 1) Engine` sets both explicitly.
- The host and plugin must agree on ID, version and generated fingerprint. Parameter names and order contribute to the fingerprint. Regenerate both sides after changes. Keep contract identities out of `plugin.json`.
- Apply `HPK_CONCURRENT` to an extension class for all non-View methods or to individual Task or sync methods. Do not mark receiver, host service or View operations.

## Remote interface requirements

- Public `virtual ~Interface() = default;`
- Only public pure virtual methods (`= 0`) with unique ordinary names (no overloads, no `operator*`, no template methods, no `volatile`, no `noexcept`, no ref-qualifiers `&`/`&&`, no variadic `...`).
- Operations must allow exceptions to propagate (transport and contract errors throw `huxerui::pluginkit::Error`).

## Supported wire types

### Scalar and leaf values

- `bool`
- Fixed-width signed and unsigned integers from `<cstdint>` (8, 16, 32 and 64 bits). Avoid `long` and `size_t`, whose widths vary across platforms.
- `float` (IEEE 754 binary32) and `double` (binary64). NaN payloads canonicalize to quiet NaN.
- UTF-8 `std::string` (invalid UTF-8 is rejected with `InvalidArgument` on write / `Protocol` on read)
- `huxerui::Bytes` (`std::vector<std::byte>`, encoded as CBOR byte string)
- `std::monostate` (useful as an empty `std::variant` alternative)
- Scoped `enum class` with a fixed-width integer underlying type (`int8_t`–`uint64_t`), defined at namespace scope or public nested record scope. Undeclared enumerator values are rejected on encode and decode.

### Containers and compound types

Use the default allocator, comparator, hash and equality types where applicable. Map decoding rejects duplicate keys.

- `std::vector<T>`
- `std::optional<T>`
- `std::array<T, N>` for `N <= 262144`. Byte arrays encode as fixed-length byte strings.
- `std::pair<A, B>`
- `std::tuple<Ts...>` (0–64 elements)
- `std::map<K, V>` and `std::unordered_map<K, V>`
- `std::variant<Ts...>` (1–64 alternatives)

### Aggregate structs

Define a non-abstract aggregate at namespace scope or as a public nested record. Use public named fields. Default member initializers, non-virtual helpers, comparisons, static members, aliases, friend declarations and public nested structs or scoped enums are allowed.

Automatic generation rejects inheritance, user-declared constructors, virtual methods or destructors, non-public data fields, bit fields, anonymous fields, template structs and recursive types.

```cpp
struct Diagnostic {
  enum class Severity : std::uint8_t { Error = 1, Warning = 2, Info = 3 };
  struct Range {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    bool operator==(const Range&) const = default;
  };
  static constexpr std::uint32_t MaxCount = 100;

  Severity severity = Severity::Info;
  Range range;
  std::string message;
  std::map<std::string, std::string> tags;
  std::variant<std::monostate, std::int32_t, std::string> code;

  bool IsError() const { return severity == Severity::Error; }
  bool operator==(const Diagnostic&) const = default;
};
```

### Custom mappings with `WireCodec<T>`

For a non-aggregate owning type or custom validation, expose a `WireCodec<T>` specialization through the contract header's include graph. Make the implementation available to both ends.

```cpp
template<>
struct huxerui::pluginkit::WireCodec<MyType> {
  using WireType = std::string;
  static WireType Encode(const MyType& value);
  static MyType Decode(WireType wire);
};
```

Explicit mappings take precedence over automatic codecs. Choose a supported owning wire type and reject invalid input in `Decode`. In-process calls pass `MyType` directly. Put validation needed in both modes in the implementation as well.

## Parameters by role

Combine multiple values, streams and receivers in any order supported by the operation's row. Pass owning values into lazy Tasks. Restrict borrowed views and const references to sync or View methods. Raw pointers and mutable reference parameters cannot cross IPC.

Declare a receiver in a separate published `HPK_REMOTE` header. The host passes a nullable `std::shared_ptr<R>` and the plugin calls the host object. A registered service instead uses `GetService<S>()` under a [managed scope](runtime-and-threading.md#calls-back-to-the-host).

| Role | Return Types | Value Params | Streams | Receivers | `std::stop_token` |
| --- | --- | --- | --- | --- | --- |
| **Extension (Task)** | `Task<T>`, `Task<void>` | By value only | `AsyncInputStream`, `AsyncOutputStream` | `std::shared_ptr<R>` (nullable) | No (use `GetInvocationStopToken()`) |
| **Extension (Subscription)** | `Task<Subscription<T>>`, `Task<Subscription<>>` | By value only | `AsyncInputStream`, `AsyncOutputStream` (scope-lived) | `std::shared_ptr<R>` (scope-lived) | No (use `ctx.StopToken()`) |
| **Extension (Sync)** | `T`, `void` | By value, `const T&`, `std::string_view`, `std::span<const std::byte>` | `InputStream`, `OutputStream` | No | Optional (at most 1, by value) |
| **Extension (View)** | `huxerui::View` (by value) | By value, `const T&`, `std::string_view`, `std::span<const std::byte>` | `AsyncInputStream`, `AsyncOutputStream` (mount-lived) | `std::shared_ptr<R>` (mount-lived) | No |
| **HostService** | `Task<T>`, `Task<void>`, or sync `T`/`void` | Same rules as Extension | `AsyncInputStream`/`AsyncOutputStream` on `Task` ops only (no sync streams) | No | No |
| **Receiver** | `Task<T>`, `Task<void>` **only** | By value only | No | No | No |

## Payload and wire limits

Ordinary CBOR requests and responses are limited to **8 MiB** each (`HPK_MAX_PAYLOAD`). Stream larger payloads in chunks up to **1 MiB** (`HPK_MAX_STREAM_CHUNK`). CBOR arrays allow **262,144 items** (`MaxArrayItems`). The generator limits type nesting to **16** levels.

Allow up to **256** factories per package. A worker session supports **64** concurrent calls, **256** retained scopes and **64** concurrent reverse callbacks, with **4** per retained View or subscription.

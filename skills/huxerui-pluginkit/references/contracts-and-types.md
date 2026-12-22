# Contracts & Wire Types Reference

## Interface Markers & Requirements

Mark published interfaces in shared SDK headers (`#include <huxerui/pluginkit/contract.h>`):

- `class HPK_REMOTE MyInterface`: derives contract ID `cpp.<sha256(qualified_name)>`, version `1`.
- `class HPK_REMOTE_CONTRACT("my.stable-id", 1) MyInterface`: sets explicit manifest-syntax contract ID and positive integer version.
- `HPK_CONCURRENT`: place on the class definition (applies to all non-`View` methods) or on individual `Task` or synchronous extension methods. Invalid on receivers and `View` methods.

Every `HPK_REMOTE` interface must satisfy:
- Public `virtual ~Interface() = default;`
- Only public pure virtual methods (`= 0`) with unique ordinary names (no overloads, no `operator*`, no template methods, no `volatile`, no `noexcept`, no ref-qualifiers `&`/`&&`, no variadic `...`).
- Operations must allow exceptions to propagate (transport and contract errors throw `huxerui::pluginkit::Error`).

## Supported Modern C++20 Wire Types

### Built-in Scalars & Leaves
- `bool`
- Fixed-width integers: `std::int8_t`, `std::uint8_t`, `std::int16_t`, `std::uint16_t`, `std::int32_t`, `std::uint32_t`, `std::int64_t`, `std::uint64_t` (avoid `long` and `size_t` which vary across platforms)
- Floating point: `float` (IEEE 754 binary32), `double` (IEEE 754 binary64); NaN payloads canonicalize to quiet NaN
- UTF-8 `std::string` (invalid UTF-8 is rejected with `InvalidArgument` on write / `Protocol` on read)
- `huxerui::Bytes` (`std::vector<std::byte>`, encoded as CBOR byte string)
- `std::monostate` (useful as an empty `std::variant` alternative)
- Scoped `enum class` with a fixed-width integer underlying type (`int8_t`–`uint64_t`), defined at namespace scope or public nested record scope. Undeclared enumerator values are rejected on encode and decode.

### Containers & Compounds (Standard Allocators/Comparators Only)
- `std::vector<T>`
- `std::optional<T>`
- `std::array<T, N>` (including `std::array<std::byte, N>` encoded as a fixed-length byte string; `N <= 262144`)
- `std::pair<A, B>`
- `std::tuple<Ts...>` (0–64 elements)
- `std::map<K, V>` (default `std::less<K>` and `std::allocator`; duplicate keys rejected on decode)
- `std::unordered_map<K, V>` (default `std::hash<K>`, `std::equal_to<K>`, `std::allocator`; duplicate keys rejected on decode)
- `std::variant<Ts...>` (1–64 alternatives)

### Aggregate Struct Rules
Structs defined at namespace scope or public nested record scope are auto-encoded when they are non-abstract aggregates:
- **Allowed**: public named non-static data fields (with optional default member initializers), non-virtual helper methods, `operator==` / `operator<=>`, `static` methods, `static constexpr` / `static` data members, `using`/`typedef` aliases, friend declarations, and public nested `struct` / `enum class` definitions.
- **Rejected**: base classes (inheritance), user-declared constructors, virtual methods or virtual destructors, private/protected non-static fields, bit fields, anonymous/unnamed fields, template structs, and recursive structs.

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

### Custom Mapping (`WireCodec<T>`)
For non-aggregate owning C++ types or types requiring custom validation, specialize `huxerui::pluginkit::WireCodec<T>` in the interface header (or an included header):

```cpp
template<>
struct huxerui::pluginkit::WireCodec<MyType> {
  using WireType = std::string; // Any supported wire type
  static WireType Encode(const MyType& value);
  static MyType Decode(WireType wire); // Throw on invalid wire input -> ErrorCode::Protocol
};
```

Explicit `WireCodec<T>` takes precedence over built-in codecs. In-process calls pass `MyType` directly without encoding.

## Parameter & Role Matrix

| Role | Return Types | Value Params | Streams | Receivers | `std::stop_token` |
| --- | --- | --- | --- | --- | --- |
| **Extension (Task)** | `Task<T>`, `Task<void>` | By value only | `AsyncInputStream`, `AsyncOutputStream` | `std::shared_ptr<R>` (nullable) | No (use `GetInvocationStopToken()`) |
| **Extension (Subscription)** | `Task<Subscription<T>>`, `Task<Subscription<>>` | By value only | `AsyncInputStream`, `AsyncOutputStream` (scope-lived) | `std::shared_ptr<R>` (scope-lived) | No (use `ctx.StopToken()`) |
| **Extension (Sync)** | `T`, `void` | By value, `const T&`, `std::string_view`, `std::span<const std::byte>` | `InputStream`, `OutputStream` | No | Optional (at most 1, by value) |
| **Extension (View)** | `huxerui::View` (by value) | By value, `const T&`, `std::string_view`, `std::span<const std::byte>` | `AsyncInputStream`, `AsyncOutputStream` (mount-lived) | `std::shared_ptr<R>` (mount-lived) | No |
| **HostService** | `Task<T>`, `Task<void>`, or sync `T`/`void` | Same rules as Extension | `AsyncInputStream`/`AsyncOutputStream` on `Task` ops only (no sync streams) | No | No |
| **Receiver** | `Task<T>`, `Task<void>` **only** | By value only | No | No | No |

## Payload & Wire Limits

- Ordinary CBOR request/response limit: **8 MiB** (`HPK_MAX_PAYLOAD`). Use streams for large payloads.
- Stream chunk limit: **1 MiB** (`HPK_MAX_STREAM_CHUNK`).
- CBOR array/container limit: **262,144 items** (`MaxArrayItems`), nesting depth **16**.
- Per-package limits: **256** factories, **64** concurrent in-flight calls, **256** retained scopes, **64** concurrent reverse callbacks total, **4** concurrent reverse callbacks per retained scope (`View` or `Subscription`).

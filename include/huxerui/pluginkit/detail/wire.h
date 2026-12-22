#pragma once

/// @file
/// @brief Bounded CBOR encoding used by generated contract bindings.

#include <huxerui/pluginkit/detail/abi.h>
#include <huxerui/pluginkit/contract.h>

#include <huxerui/data.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <concepts>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace huxerui::pluginkit {

/// @brief Maximum encoded payload size in bytes for a single request or response.
inline constexpr std::size_t MaxPayload = HPK_MAX_PAYLOAD;

namespace detail {

inline bool IsUtf8(std::string_view text) {
  for (std::size_t offset = 0; offset < text.size();) {
    const auto first = static_cast<unsigned char>(text[offset++]);
    if (first < 0x80) continue;
    if (first < 0xc2 || first > 0xf4) return false;

    const unsigned count = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
    if (count > text.size() - offset) return false;
    std::uint32_t value = first & (0x7fu >> (count + 1));
    for (unsigned i = 0; i < count; ++i) {
      const auto next = static_cast<unsigned char>(text[offset++]);
      if ((next & 0xc0) != 0x80) return false;
      value = (value << 6) | (next & 0x3f);
    }
    constexpr std::uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    if (value < minimum[count] || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return false;
  }
  return true;
}

inline constexpr std::size_t MaxArrayItems = 256 * 1024;

class Writer {
public:
  void Byte(std::uint8_t value) {
    RequireSpace(1);
    bytes_.push_back(static_cast<std::byte>(value));
  }

  void Head(unsigned major, std::uint64_t value) {
    if (value < 24) {
      Byte(static_cast<std::uint8_t>((major << 5) | value));
      return;
    }
    const unsigned width = value <= UINT8_MAX ? 1 : value <= UINT16_MAX ? 2 : value <= UINT32_MAX ? 4 : 8;
    const unsigned additional = width == 1 ? 24 : width == 2 ? 25 : width == 4 ? 26 : 27;
    Byte(static_cast<std::uint8_t>((major << 5) | additional));
    for (unsigned i = width; i > 0; --i) Byte(static_cast<std::uint8_t>(value >> ((i - 1) * 8)));
  }

  void Array(std::size_t count) {
    if (count > MaxArrayItems) throw Error(ErrorCode::PayloadTooLarge, "CBOR array exceeds the item limit");
    Head(4, count);
  }

  void Text(std::string_view text) {
    RequireSpace(text.size());
    if (!IsUtf8(text)) throw Error(ErrorCode::InvalidArgument, "CBOR text must be UTF-8");
    Head(3, text.size());
    RequireSpace(text.size());
    const auto bytes = std::as_bytes(std::span(text));
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
  }

  /// Writes a length-prefixed CBOR byte string for an embedded request.
  void Blob(std::span<const std::byte> bytes) {
    Head(2, bytes.size());
    RequireSpace(bytes.size());
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
  }

  Bytes Finish() && { return std::move(bytes_); }

private:
  void RequireSpace(std::size_t size) const {
    if (size > MaxPayload - bytes_.size()) throw Error(ErrorCode::PayloadTooLarge, "CBOR payload exceeds the byte limit");
  }

  Bytes bytes_;
};

class Reader {
public:
  explicit Reader(std::span<const std::byte> data) : remaining_(data) {
    if (data.size() > MaxPayload) throw Error(ErrorCode::PayloadTooLarge, "CBOR payload exceeds the byte limit");
  }

  std::uint8_t Byte() {
    if (remaining_.empty()) Invalid();
    const auto value = std::to_integer<std::uint8_t>(remaining_.front());
    remaining_ = remaining_.subspan(1);
    return value;
  }

  bool TakeNull() {
    if (remaining_.empty() || remaining_.front() != std::byte{0xf6}) return false;
    Byte();
    return true;
  }

  std::uint64_t Head(unsigned major) {
    const auto first = Byte();
    if (static_cast<unsigned>(first >> 5) != major) Invalid();
    return Argument(first);
  }

  std::pair<unsigned, std::uint64_t> Integer() {
    const auto first = Byte();
    const unsigned major = first >> 5;
    if (major > 1) Invalid();
    return {major, Argument(first)};
  }

  std::size_t Array() {
    const auto count = Head(4);
    // Each item needs at least one byte. Check before a generated decoder reserves storage.
    if (count > MaxArrayItems || count > remaining_.size()) Invalid();
    return static_cast<std::size_t>(count);
  }

  void Record(std::size_t fields) {
    if (Array() != fields) Invalid();
  }

  std::string Text() {
    const auto size = Head(3);
    if (size > remaining_.size()) Invalid();
    const auto text = std::string_view(reinterpret_cast<const char*>(remaining_.data()), static_cast<std::size_t>(size));
    if (!IsUtf8(text)) Invalid();
    remaining_ = remaining_.subspan(static_cast<std::size_t>(size));
    return std::string(text);
  }

  /// Reads a CBOR byte string into storage owned by the caller.
  Bytes Blob() {
    const auto size = Head(2);
    if (size > remaining_.size()) Invalid();
    const auto bytes = remaining_.first(static_cast<std::size_t>(size));
    remaining_ = remaining_.subspan(bytes.size());
    return Bytes(bytes.begin(), bytes.end());
  }

  void Finish() const {
    if (!remaining_.empty()) Invalid();
  }

  std::span<const std::byte> Remaining() const noexcept { return remaining_; }

  [[noreturn]] static void Invalid() { throw Error(ErrorCode::Protocol, "Invalid CBOR payload for the contract"); }

private:
  std::uint64_t Argument(std::uint8_t first) {
    const unsigned additional = first & 31;
    if (additional < 24) return additional;
    if (additional > 27) Invalid();
    const unsigned width = 1u << (additional - 24);
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) value = (value << 8) | Byte();
    return value;
  }

  std::span<const std::byte> remaining_;
};

// Generated record and mapping specializations belong to the interface that selected their wire shape.
template<class T, class Interface = void>
struct Codec;

template<class T, class Interface, class WireType>
struct MappedCodec {
  using Mapping = WireCodec<T>;
  static_assert(std::same_as<typename Mapping::WireType, WireType>, "WireCodec::WireType differs from the generated contract");

  static void Write(Writer& writer, const T& value) {
    static_assert(std::same_as<decltype(Mapping::Encode(value)), WireType>, "WireCodec::Encode must return WireType");
    Codec<WireType, Interface>::Write(writer, Mapping::Encode(value));
  }

  static T Read(Reader& reader) {
    auto value = Codec<WireType, Interface>::Read(reader);
    static_assert(std::same_as<decltype(Mapping::Decode(std::move(value))), T>, "WireCodec::Decode must return T");
    try {
      return Mapping::Decode(std::move(value));
    } catch (const std::bad_alloc&) {
      throw;
    } catch (...) {
      throw Error(ErrorCode::Protocol, "Invalid representation for a custom contract value");
    }
  }
};

template<std::integral T, class Interface>
struct Codec<T, Interface> {
  static void Write(Writer& writer, T value) {
    if constexpr (std::signed_integral<T>) {
      if (value < 0) {
        writer.Head(1, static_cast<std::uint64_t>(-(value + 1)));
        return;
      }
    }
    writer.Head(0, static_cast<std::uint64_t>(value));
  }

  static T Read(Reader& reader) {
    const auto [major, value] = reader.Integer();
    if (value > static_cast<std::uint64_t>((std::numeric_limits<T>::max)())) Reader::Invalid();
    if (major == 0) return static_cast<T>(value);
    if constexpr (std::signed_integral<T>) return static_cast<T>(-1 - static_cast<T>(value));
    Reader::Invalid();
  }
};

template<class Interface>
struct Codec<bool, Interface> {
  static void Write(Writer& writer, bool value) { writer.Byte(value ? 0xf5 : 0xf4); }
  static bool Read(Reader& reader) {
    const auto value = reader.Byte();
    if (value != 0xf4 && value != 0xf5) Reader::Invalid();
    return value == 0xf5;
  }
};

// IEEE 754 binary32 (CBOR major 7, AI=26); canonicalizes NaN payloads to quiet NaN on write.
template<class Interface>
struct Codec<float, Interface> {
  static void Write(Writer& writer, float value) {
    if (std::isnan(value)) value = std::numeric_limits<float>::quiet_NaN();
    writer.Byte(0xfa);
    const auto bits = std::bit_cast<std::uint32_t>(value);
    for (unsigned i = 4; i > 0; --i) writer.Byte(static_cast<std::uint8_t>(bits >> ((i - 1) * 8)));
  }

  static float Read(Reader& reader) {
    if (reader.Byte() != 0xfa) Reader::Invalid();
    std::uint32_t bits = 0;
    for (unsigned i = 0; i < 4; ++i) bits = (bits << 8) | reader.Byte();
    return std::bit_cast<float>(bits);
  }
};

// IEEE 754 binary64 (CBOR major 7, AI=27); canonicalizes NaN payloads to quiet NaN on write.
template<class Interface>
struct Codec<double, Interface> {
  static void Write(Writer& writer, double value) {
    if (std::isnan(value)) value = std::numeric_limits<double>::quiet_NaN();
    writer.Byte(0xfb);
    const auto bits = std::bit_cast<std::uint64_t>(value);
    for (unsigned i = 8; i > 0; --i) writer.Byte(static_cast<std::uint8_t>(bits >> ((i - 1) * 8)));
  }

  static double Read(Reader& reader) {
    if (reader.Byte() != 0xfb) Reader::Invalid();
    std::uint64_t bits = 0;
    for (unsigned i = 0; i < 8; ++i) bits = (bits << 8) | reader.Byte();
    return std::bit_cast<double>(bits);
  }
};

// Encodes huxerui::Bytes (std::vector<std::byte>) as a CBOR byte string instead of an element array.
template<class Interface>
struct Codec<Bytes, Interface> {
  static void Write(Writer& writer, const Bytes& value) { writer.Blob(value); }
  static Bytes Read(Reader& reader) { return reader.Blob(); }
};

template<class Interface>
struct Codec<std::span<const std::byte>, Interface> {
  static void Write(Writer& writer, std::span<const std::byte> value) { writer.Blob(value); }
};

template<class Interface>
struct Codec<std::string, Interface> {
  static void Write(Writer& writer, const std::string& value) { writer.Text(value); }
  static std::string Read(Reader& reader) { return reader.Text(); }
};

template<class Interface>
struct Codec<std::string_view, Interface> {
  static void Write(Writer& writer, std::string_view value) { writer.Text(value); }
};

template<class Interface>
struct Codec<std::monostate, Interface> {
  static void Write(Writer& writer, std::monostate) { writer.Byte(0xf6); }
  static std::monostate Read(Reader& reader) {
    if (!reader.TakeNull()) Reader::Invalid();
    return {};
  }
};

// Activation settings use one encoded value map for the worker request and the plugin ABI.
template<>
struct Codec<SettingValues> {
  static void Write(Writer& writer, const SettingValues& values) {
    writer.Array(values.size());
    for (const auto& [key, value] : values) {
      writer.Array(3);
      writer.Text(key);
      writer.Byte(static_cast<std::uint8_t>(value.index()));
      std::visit([&](const auto& item) { Codec<std::remove_cvref_t<decltype(item)>>::Write(writer, item); }, value);
    }
  }

  static SettingValues Read(Reader& reader) {
    SettingValues values;
    const auto count = reader.Array();
    for (std::size_t i = 0; i < count; ++i) {
      reader.Record(3);
      auto key = reader.Text();
      auto value = ReadValue(reader);
      if (key.empty() || !values.emplace(std::move(key), std::move(value)).second) Reader::Invalid();
    }
    return values;
  }

private:
  static SettingValue ReadValue(Reader& reader) {
    switch (reader.Byte()) {
      case 0: return Codec<bool>::Read(reader);
      case 1: return Codec<std::int64_t>::Read(reader);
      case 2: return Codec<std::string>::Read(reader);
      default: Reader::Invalid();
    }
  }
};

template<class T, class Interface>
  requires (!std::same_as<T, std::byte>)
struct Codec<std::vector<T>, Interface> {
  static void Write(Writer& writer, const std::vector<T>& values) {
    writer.Array(values.size());
    for (const auto& value : values) Codec<T, Interface>::Write(writer, value);
  }

  static std::vector<T> Read(Reader& reader) {
    const auto count = reader.Array();
    std::vector<T> values;
    values.reserve(count);
    for (std::size_t i = 0; i < count; ++i) values.push_back(Codec<T, Interface>::Read(reader));
    return values;
  }
};

template<class T, class Interface>
struct Codec<std::optional<T>, Interface> {
  // Wrap present values in an array so an empty inner optional has its own representation.
  static void Write(Writer& writer, const std::optional<T>& value) {
    if (value) {
      writer.Array(1);
      Codec<T, Interface>::Write(writer, *value);
    } else {
      writer.Byte(0xf6);
    }
  }

  static std::optional<T> Read(Reader& reader) {
    if (reader.TakeNull()) return std::nullopt;
    reader.Record(1);
    return std::optional<T>(std::in_place, Codec<T, Interface>::Read(reader));
  }
};

template<std::size_t N, class Interface>
struct Codec<std::array<std::byte, N>, Interface> {
  static void Write(Writer& writer, const std::array<std::byte, N>& values) {
    writer.Blob(values);
  }

  static std::array<std::byte, N> Read(Reader& reader) {
    const auto blob = reader.Blob();
    if (blob.size() != N) Reader::Invalid();
    std::array<std::byte, N> values{};
    std::copy(blob.begin(), blob.end(), values.begin());
    return values;
  }
};

template<class T, std::size_t N, class Interface>
  requires (!std::same_as<T, std::byte>)
struct Codec<std::array<T, N>, Interface> {
  static void Write(Writer& writer, const std::array<T, N>& values) {
    writer.Array(N);
    for (const auto& value : values) Codec<T, Interface>::Write(writer, value);
  }

  static std::array<T, N> Read(Reader& reader) {
    reader.Record(N);
    if constexpr (std::default_initializable<T>) {
      std::array<T, N> values{};
      for (std::size_t i = 0; i < N; ++i) values[i] = Codec<T, Interface>::Read(reader);
      return values;
    } else {
      return ReadNonDefault(reader, std::make_index_sequence<N>{});
    }
  }

private:
  template<std::size_t... I>
  static std::array<T, N> ReadNonDefault(Reader& reader, std::index_sequence<I...>) {
    return {(static_cast<void>(I), Codec<T, Interface>::Read(reader))...};
  }
};

template<class A, class B, class Interface>
struct Codec<std::pair<A, B>, Interface> {
  static void Write(Writer& writer, const std::pair<A, B>& value) {
    writer.Array(2);
    Codec<A, Interface>::Write(writer, value.first);
    Codec<B, Interface>::Write(writer, value.second);
  }

  static std::pair<A, B> Read(Reader& reader) {
    reader.Record(2);
    auto first = Codec<A, Interface>::Read(reader);
    auto second = Codec<B, Interface>::Read(reader);
    return {std::move(first), std::move(second)};
  }
};

template<class... Ts, class Interface>
struct Codec<std::tuple<Ts...>, Interface> {
  static void Write(Writer& writer, const std::tuple<Ts...>& value) {
    writer.Array(sizeof...(Ts));
    std::apply([&](const auto&... items) { (Codec<Ts, Interface>::Write(writer, items), ...); }, value);
  }

  static std::tuple<Ts...> Read(Reader& reader) {
    reader.Record(sizeof...(Ts));
    return std::tuple<Ts...>{Codec<Ts, Interface>::Read(reader)...};
  }
};

template<class K, class V, class Interface>
struct Codec<std::map<K, V>, Interface> {
  static void Write(Writer& writer, const std::map<K, V>& values) {
    writer.Array(values.size());
    for (const auto& [key, value] : values) {
      writer.Array(2);
      Codec<K, Interface>::Write(writer, key);
      Codec<V, Interface>::Write(writer, value);
    }
  }

  static std::map<K, V> Read(Reader& reader) {
    const auto count = reader.Array();
    std::map<K, V> values;
    for (std::size_t i = 0; i < count; ++i) {
      reader.Record(2);
      auto key = Codec<K, Interface>::Read(reader);
      auto value = Codec<V, Interface>::Read(reader);
      if (!values.emplace(std::move(key), std::move(value)).second) Reader::Invalid();
    }
    return values;
  }
};

template<class K, class V, class Interface>
struct Codec<std::unordered_map<K, V>, Interface> {
  static void Write(Writer& writer, const std::unordered_map<K, V>& values) {
    writer.Array(values.size());
    for (const auto& [key, value] : values) {
      writer.Array(2);
      Codec<K, Interface>::Write(writer, key);
      Codec<V, Interface>::Write(writer, value);
    }
  }

  static std::unordered_map<K, V> Read(Reader& reader) {
    const auto count = reader.Array();
    std::unordered_map<K, V> values;
    values.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      reader.Record(2);
      auto key = Codec<K, Interface>::Read(reader);
      auto value = Codec<V, Interface>::Read(reader);
      if (!values.emplace(std::move(key), std::move(value)).second) Reader::Invalid();
    }
    return values;
  }
};

template<class... Ts, class Interface>
struct Codec<std::variant<Ts...>, Interface> {
  static void Write(Writer& writer, const std::variant<Ts...>& value) {
    if (value.valueless_by_exception()) throw Error(ErrorCode::InvalidArgument, "Variant is valueless");
    writer.Array(2);
    Codec<std::uint32_t>::Write(writer, static_cast<std::uint32_t>(value.index()));
    WriteAlternative<0>(writer, value);
  }

  static std::variant<Ts...> Read(Reader& reader) {
    reader.Record(2);
    const auto index = Codec<std::uint32_t>::Read(reader);
    if (index >= sizeof...(Ts)) Reader::Invalid();
    return ReadAlternative<0>(reader, index);
  }

private:
  template<std::size_t I>
  static void WriteAlternative(Writer& writer, const std::variant<Ts...>& value) {
    if constexpr (I < sizeof...(Ts)) {
      if (value.index() == I) {
        using Alt = std::variant_alternative_t<I, std::variant<Ts...>>;
        Codec<Alt, Interface>::Write(writer, std::get<I>(value));
        return;
      }
      WriteAlternative<I + 1>(writer, value);
    }
  }

  template<std::size_t I>
  static std::variant<Ts...> ReadAlternative(Reader& reader, std::uint32_t index) {
    if constexpr (I < sizeof...(Ts)) {
      if (index == I) {
        using Alt = std::variant_alternative_t<I, std::variant<Ts...>>;
        return std::variant<Ts...>(std::in_place_index<I>, Codec<Alt, Interface>::Read(reader));
      }
      return ReadAlternative<I + 1>(reader, index);
    }
    Reader::Invalid();
  }
};

template<class Interface, class T>
Bytes Encode(const T& value) {
  Writer writer;
  Codec<T, Interface>::Write(writer, value);
  return std::move(writer).Finish();
}

template<class Interface, class... Args>
Bytes EncodeArguments(const Args&... args) {
  Writer writer;
  writer.Array(sizeof...(Args));
  (Codec<Args, Interface>::Write(writer, args), ...);
  return std::move(writer).Finish();
}

inline std::uint32_t ReadSlot(Reader& reader, std::uint32_t expected) {
  if (Codec<std::uint32_t>::Read(reader) != expected) Reader::Invalid();
  return expected;
}

template<class T, class Interface>
T Decode(std::span<const std::byte> bytes) {
  Reader reader(bytes);
  auto result = Codec<T, Interface>::Read(reader);
  reader.Finish();
  return result;
}

} // namespace detail
} // namespace huxerui::pluginkit

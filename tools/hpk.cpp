#include "digest.h"
#include "hpk_clang.h"
#include "hpk_commands.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>

namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using huxerui::pluginkit::Error;
using huxerui::pluginkit::ErrorCode;
using namespace huxerui::pluginkit::detail;

std::string Text(CXString value) {
  const auto* characters = Clang().clang_getCString(value);
  std::string result = characters ? characters : "";
  Clang().clang_disposeString(value);
  return result;
}

std::vector<CXCursor> Children(CXCursor parent) {
  struct Visit {
    std::vector<CXCursor> children;
    std::exception_ptr error;
  } visit;
  Clang().clang_visitChildren(parent, [](CXCursor cursor, CXCursor, CXClientData data) noexcept {
    auto& visit = *static_cast<Visit*>(data);
    try {
      visit.children.push_back(cursor);
      return CXChildVisit_Continue;
    } catch (...) {
      visit.error = std::current_exception();
      return CXChildVisit_Break;
    }
  }, &visit);
  if (visit.error) std::rethrow_exception(visit.error);
  return std::move(visit.children);
}

std::string Name(CXCursor cursor) { return Text(Clang().clang_getCursorSpelling(cursor)); }

fs::path CursorPath(CXFile file) {
  const auto path = Text(Clang().clang_getFileName(file));
  return fs::path(std::u8string(path.begin(), path.end()));
}

std::string QualifiedName(CXCursor cursor) {
  auto name = Name(cursor);
  for (auto parent = Clang().clang_getCursorSemanticParent(cursor);
       parent.kind == CXCursor_Namespace || parent.kind == CXCursor_ClassDecl || parent.kind == CXCursor_StructDecl;
       parent = Clang().clang_getCursorSemanticParent(parent)) {
    name = Name(parent) + "::" + name;
  }
  return name;
}

std::string StandardTemplateName(CXCursor declaration) {
  auto scope = Clang().clang_getCursorSemanticParent(declaration);
  while (scope.kind == CXCursor_Namespace && Clang().clang_Cursor_isInlineNamespace(scope)) {
    scope = Clang().clang_getCursorSemanticParent(scope);
  }
  if (scope.kind == CXCursor_Namespace && QualifiedName(scope) == "std") {
    return "std::" + Name(declaration);
  }
  return QualifiedName(declaration);
}

bool InHeader(CXCursor cursor) { return Clang().clang_Location_isFromMainFile(Clang().clang_getCursorLocation(cursor)) != 0; }

[[noreturn]] void Reject(CXCursor cursor, std::string_view message) {
  CXFile file = nullptr;
  unsigned line = 0;
  unsigned column = 0;
  Clang().clang_getSpellingLocation(Clang().clang_getCursorLocation(cursor), &file, &line, &column, nullptr);
  const auto name = file ? Text(Clang().clang_getFileName(file)) : "contract";
  throw Error(ErrorCode::InvalidArgument, name + ":" + std::to_string(line) + ":" + std::to_string(column) +
              ": " + std::string(message));
}

struct Type {
  std::string cpp;
  std::string wire;
};

struct Field {
  std::string name;
  Type type;
};

struct Enumerator {
  std::string name;
  std::int64_t signed_value = 0;
  std::uint64_t unsigned_value = 0;
};

struct EnumCodec {
  std::string underlying_cpp;
  std::string underlying_wire;
  bool is_unsigned = false;
  std::vector<Enumerator> values;
};

struct ValueCodec {
  std::string cpp;
  std::vector<Field> fields;
  std::optional<Type> representation;
  std::optional<EnumCodec> enumeration;
};

enum class ParameterKind { Value, Stream, Receiver, StopToken };
enum class BorrowedView { None, StringView, ByteSpan };

struct Parameter {
  ParameterKind kind;
  Type type;
  std::string name;
  bool reference = false;
  BorrowedView view = BorrowedView::None;
  fs::path receiver_source;
  std::string receiver_schema;
};

struct Operation {
  std::string name;
  Type response;
  std::vector<Parameter> parameters;
  bool async;
  bool is_const;
  bool concurrent = false;
  std::optional<Type> subscription_value;

  bool ReturnsView() const { return response.wire == "View"; }
  bool ReturnsSubscription() const { return subscription_value.has_value(); }

  bool HasStreams() const {
    return std::ranges::any_of(parameters, [](const auto& p) { return p.kind == ParameterKind::Stream; });
  }

  bool HasReceivers() const {
    return std::ranges::any_of(parameters, [](const auto& p) { return p.kind == ParameterKind::Receiver; });
  }

  bool HasStopToken() const {
    return std::ranges::any_of(parameters, [](const auto& p) { return p.kind == ParameterKind::StopToken; });
  }

  bool HasGrants() const {
    return std::ranges::any_of(parameters, [](const auto& p) {
      return p.kind == ParameterKind::Stream || p.kind == ParameterKind::Receiver;
    });
  }

  std::size_t WireParameterCount() const {
    return static_cast<std::size_t>(std::ranges::count_if(parameters, [](const auto& p) {
      return p.kind != ParameterKind::StopToken;
    }));
  }

  std::string StopTokenArgument() const {
    for (std::size_t i = 0; i < parameters.size(); ++i) {
      if (parameters[i].kind == ParameterKind::StopToken) return "arg" + std::to_string(i + 1);
    }
    return "{}";
  }
};

std::string StreamType(CXType type) {
  const auto canonical = Clang().clang_getCanonicalType(type);
  if (canonical.kind != CXType_Record) return {};
  const auto name = QualifiedName(Clang().clang_getTypeDeclaration(canonical));
  for (const std::string_view stream : {"InputStream", "OutputStream", "AsyncInputStream", "AsyncOutputStream"}) {
    if (name == std::string("huxerui::") + std::string(stream)) return std::string(stream);
  }
  return {};
}

CXType PluginKitArgument(CXType type, std::string_view name) {
  const auto canonical = Clang().clang_getCanonicalType(type);
  if (StandardTemplateName(Clang().clang_getTypeDeclaration(canonical)) == name &&
      !Clang().clang_isConstQualifiedType(canonical) && !Clang().clang_isVolatileQualifiedType(canonical)) {
    auto argument = Clang().clang_Type_getTemplateArgumentAsType(type, 0);
    if (argument.kind == CXType_Invalid) argument = Clang().clang_Type_getTemplateArgumentAsType(canonical, 0);
    return argument;
  }
  return CXType{CXType_Invalid, {}};
}

bool IsRemote(CXCursor cursor) {
  return std::ranges::any_of(Children(cursor), [](CXCursor child) {
    return child.kind == CXCursor_AnnotateAttr && Name(child) == "hpk.remote";
  });
}

bool IsConcurrent(CXCursor cursor) {
  return std::ranges::any_of(Children(cursor), [](CXCursor child) {
    return child.kind == CXCursor_AnnotateAttr && Name(child) == "hpk.concurrent";
  });
}

struct HeaderInterfaces {
  std::vector<CXCursor> definitions;
  bool uses_marker = false;
};

void FindInterfaces(CXCursor parent, HeaderInterfaces& interfaces) {
  for (const auto cursor : Children(parent)) {
    if (!InHeader(cursor)) continue;
    if (cursor.kind == CXCursor_MacroExpansion) {
      const auto name = Name(cursor);
      if (name == "HPK_REMOTE" || name == "HPK_REMOTE_CONTRACT") interfaces.uses_marker = true;
    } else if (cursor.kind == CXCursor_Namespace || cursor.kind == CXCursor_LinkageSpec) {
      FindInterfaces(cursor, interfaces);
    } else if ((cursor.kind == CXCursor_ClassDecl || cursor.kind == CXCursor_StructDecl) &&
               Clang().clang_isCursorDefinition(cursor)) {
      if (IsRemote(cursor)) interfaces.definitions.push_back(cursor);
      FindInterfaces(cursor, interfaces);
    }
  }
}

std::pair<std::string, std::uint32_t> ContractIdentity(CXCursor interface, std::string_view qualified_name) {
  constexpr std::string_view prefix = "hpk.contract:";
  for (const auto child : Children(interface)) {
    if (child.kind != CXCursor_AnnotateAttr) continue;
    const auto annotation = Name(child);
    if (!annotation.starts_with(prefix)) continue;
    const std::string_view identity(annotation.data() + prefix.size(), annotation.size() - prefix.size());
    const auto separator = identity.find(':');
    const auto id = identity.substr(0, separator);
    if (separator == std::string_view::npos || !IsId(id)) Reject(interface, "Invalid explicit contract ID");
    std::uint32_t version = 0;
    const auto number = identity.substr(separator + 1);
    const auto conversion = std::from_chars(number.data(), number.data() + number.size(), version);
    if (conversion.ec != std::errc{} || conversion.ptr != number.data() + number.size() || !version) {
      Reject(interface, "The explicit contract version must be a positive 32-bit decimal integer");
    }
    return {std::string(id), version};
  }
  return {"cpp." + Sha256(AsBytes(qualified_name)), 1};
}

struct CodecDefinition {
  CXType value;
  CXCursor declaration;
};

struct StandardValue {
  std::string_view name;
  std::string_view wire;
};

// Resolved against <cstdint> typedefs so fixed-width enum underlying types match identically on LP64 and LLP64.
struct EnumIntegerValue {
  std::string_view name;
  bool is_unsigned;
};

constexpr std::array<StandardValue, 9> StandardValues{{
    {"int8_t", "int8_t"}, {"uint8_t", "uint8_t"},
    {"int16_t", "int16_t"}, {"uint16_t", "uint16_t"},
    {"int32_t", "int32_t"}, {"uint32_t", "uint32_t"},
    {"int64_t", "int64_t"}, {"uint64_t", "uint64_t"},
    {"string", "text"},
}};

constexpr std::array<EnumIntegerValue, 8> EnumIntegerValues{{
    {"int8_t", false}, {"uint8_t", true}, {"int16_t", false}, {"uint16_t", true},
    {"int32_t", false}, {"uint32_t", true}, {"int64_t", false}, {"uint64_t", true},
}};

struct WireDefinitions {
  std::vector<CodecDefinition> codecs;
  std::array<CXType, StandardValues.size()> values{};
  std::array<CXType, EnumIntegerValues.size()> enum_integers{};
};

void FindWireDefinitions(CXCursor scope, WireDefinitions& definitions) {
  for (const auto cursor : Children(scope)) {
    if (cursor.kind == CXCursor_Namespace || cursor.kind == CXCursor_LinkageSpec) {
      FindWireDefinitions(cursor, definitions);
    } else if ((cursor.kind == CXCursor_StructDecl || cursor.kind == CXCursor_ClassDecl) &&
               Clang().clang_isCursorDefinition(cursor) && Name(cursor) == "WireCodec") {
      const auto primary = Clang().clang_getSpecializedCursorTemplate(cursor);
      if (Clang().clang_Cursor_isNull(primary) || QualifiedName(primary) != "huxerui::pluginkit::WireCodec") continue;
      const auto value = Clang().clang_Type_getTemplateArgumentAsType(Clang().clang_getCursorType(cursor), 0);
      if (value.kind != CXType_Invalid) definitions.codecs.push_back({Clang().clang_getCanonicalType(value), cursor});
    } else if (cursor.kind == CXCursor_TypedefDecl || cursor.kind == CXCursor_TypeAliasDecl) {
      const auto name = Name(cursor);
      // Some standard libraries make the C integer typedefs visible in std with using declarations.
      const bool global_integer = name != "string" && Clang().clang_getCursorSemanticParent(cursor).kind == CXCursor_TranslationUnit &&
          Clang().clang_Location_isInSystemHeader(Clang().clang_getCursorLocation(cursor));
      const bool in_std = global_integer || StandardTemplateName(cursor) == "std::" + name;
      if (!in_std) continue;
      const auto canonical = Clang().clang_getCanonicalType(Clang().clang_getCursorType(cursor));
      if (const auto value = std::ranges::find(StandardValues, name, &StandardValue::name);
          value != StandardValues.end()) {
        definitions.values[value - StandardValues.begin()] = canonical;
      }
      if (const auto integer = std::ranges::find(EnumIntegerValues, name, &EnumIntegerValue::name);
          integer != EnumIntegerValues.end()) {
        definitions.enum_integers[integer - EnumIntegerValues.begin()] = canonical;
      }
    }
  }
}

CXFile SourceFile(CXCursor cursor) {
  CXFile file = nullptr;
  Clang().clang_getSpellingLocation(Clang().clang_getCursorLocation(cursor), &file, nullptr, nullptr, nullptr);
  return file;
}

Json DescribeRecord(const ValueCodec& record) {
  auto fields = Json::array();
  for (const auto& field : record.fields) {
    fields.push_back({{"number", fields.size() + 1}, {"name", field.name}, {"type", field.type.wire}});
  }
  return {{"name", record.cpp.substr(2)}, {"fields", std::move(fields)}};
}

Json DescribeEnum(const ValueCodec& codec) {
  const auto& enumeration = *codec.enumeration;
  auto values = Json::array();
  for (const auto& item : enumeration.values) {
    if (enumeration.is_unsigned) {
      values.push_back({{"name", item.name}, {"value", item.unsigned_value}});
    } else {
      values.push_back({{"name", item.name}, {"value", item.signed_value}});
    }
  }
  return {{"name", codec.cpp.substr(2)}, {"underlying", enumeration.underlying_wire}, {"values", std::move(values)}};
}

std::optional<Type> BuiltinWireType(CXType type, const WireDefinitions& definitions) {
  if (type.kind == CXType_Bool) return Type{"bool", "bool"};
  if (type.kind == CXType_Float) return Type{"float", "float32"};
  if (type.kind == CXType_Double) return Type{"double", "float64"};
  for (std::size_t i = 0; i < StandardValues.size(); ++i) {
    if (definitions.values[i].kind != CXType_Invalid && Clang().clang_equalTypes(type, definitions.values[i])) {
      const auto& value = StandardValues[i];
      return Type{"std::" + std::string(value.name), std::string(value.wire)};
    }
  }
  return std::nullopt;
}

CXType TemplateTypeArg(CXType type, CXType canonical, unsigned index) {
  auto arg = Clang().clang_Type_getTemplateArgumentAsType(type, index);
  if (arg.kind == CXType_Invalid) arg = Clang().clang_Type_getTemplateArgumentAsType(canonical, index);
  return arg;
}

bool IsStdByte(CXType type) {
  const auto canonical = Clang().clang_getCanonicalType(type);
  return canonical.kind == CXType_Enum &&
      StandardTemplateName(Clang().clang_getTypeDeclaration(canonical)) == "std::byte";
}

bool IsStringView(CXType canonical) {
  if (canonical.kind != CXType_Record) return false;
  const auto decl = Clang().clang_getTypeDeclaration(canonical);
  if (StandardTemplateName(decl) != "std::basic_string_view") return false;
  if (Clang().clang_Type_getNumTemplateArguments(canonical) != 2) return false;
  const auto ch = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 0));
  const auto traits = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 1));
  return (ch.kind == CXType_Char_S || ch.kind == CXType_Char_U) &&
      StandardTemplateName(Clang().clang_getTypeDeclaration(traits)) == "std::char_traits";
}

bool IsByteSpan(CXType canonical) {
  if (canonical.kind != CXType_Record) return false;
  const auto decl = Clang().clang_getTypeDeclaration(canonical);
  if (StandardTemplateName(decl) != "std::span") return false;
  const auto elem = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 0));
  if (!Clang().clang_isConstQualifiedType(elem) || Clang().clang_isVolatileQualifiedType(elem) || !IsStdByte(elem)) {
    return false;
  }
  if (Clang().clang_Cursor_getNumTemplateArguments(decl) < 2 ||
      Clang().clang_Cursor_getTemplateArgumentKind(decl, 1) != CXTemplateArgumentKind_Integral) {
    return false;
  }
  return Clang().clang_Cursor_getTemplateArgumentUnsignedValue(decl, 1) == std::dynamic_extent;
}

bool IsStopToken(CXType canonical) {
  return canonical.kind == CXType_Record &&
      StandardTemplateName(Clang().clang_getTypeDeclaration(canonical)) == "std::stop_token";
}

bool IsNamedContractScope(CXCursor declaration) {
  auto cur = declaration;
  for (auto parent = Clang().clang_getCursorSemanticParent(cur);
       parent.kind != CXCursor_TranslationUnit;
       cur = parent, parent = Clang().clang_getCursorSemanticParent(parent)) {
    if (parent.kind == CXCursor_Namespace) {
      if (Name(parent).empty()) return false;
    } else if (parent.kind == CXCursor_StructDecl || parent.kind == CXCursor_ClassDecl) {
      if (Name(parent).empty() || !Clang().clang_Cursor_isNull(Clang().clang_getSpecializedCursorTemplate(parent)) ||
          Clang().clang_getCXXAccessSpecifier(cur) != CX_CXXPublic) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

class Schema {
public:
  Schema(CXCursor interface, const WireDefinitions& definitions, bool receiver = false)
      : interface_name(QualifiedName(interface)), definitions_(definitions) {
    if (!IsRemote(interface)) Reject(interface, "Mark the interface class with HPK_REMOTE");
    const bool interface_concurrent = IsConcurrent(interface);
    if (receiver && interface_concurrent) {
      Reject(interface, "HPK_CONCURRENT is only valid on extension interfaces");
    }
    bool destructor = false;
    std::set<std::string> names;
    for (const auto cursor : Children(interface)) {
      if (cursor.kind == CXCursor_CXXAccessSpecifier || Clang().clang_isAttribute(cursor.kind)) continue;
      if (cursor.kind == CXCursor_Destructor && Clang().clang_getCXXAccessSpecifier(cursor) == CX_CXXPublic &&
          Clang().clang_CXXMethod_isVirtual(cursor)) {
        destructor = true;
        continue;
      }
      const auto count = Clang().clang_Cursor_getNumArguments(cursor);
      if (cursor.kind != CXCursor_CXXMethod || Clang().clang_getCXXAccessSpecifier(cursor) != CX_CXXPublic ||
          !Clang().clang_CXXMethod_isPureVirtual(cursor) || count < 0 ||
          Clang().clang_Cursor_isVariadic(cursor) || Clang().clang_Type_getCXXRefQualifier(Clang().clang_getCursorType(cursor)) != CXRefQualifier_None) {
        Reject(cursor, "Expected a public pure virtual operation with a typed parameter list");
      }
      const auto exception_spec = Clang().clang_getCursorExceptionSpecificationType(cursor);
      if (exception_spec != CXCursor_ExceptionSpecificationKind_None) {
        Reject(cursor, "Remote operations must allow transport errors to propagate");
      }
      const auto name = Name(cursor);
      const auto method_type = Text(Clang().clang_getTypeSpelling(Clang().clang_getCursorType(cursor)));
      const auto qualifiers = std::string_view(method_type).substr(method_type.rfind(')') + 1);
      if (qualifiers.find("volatile") != std::string_view::npos) {
        Reject(cursor, "Remote operations cannot be volatile-qualified");
      }
      if (name.starts_with("operator") || name == "Extension" || name == "Callback" || name == "ServiceHandle" ||
          !names.insert(name).second) {
        Reject(cursor, "Operation names must be unique ordinary method names");
      }
      auto result = Clang().clang_getCursorResultType(cursor);
      const auto task_result = PluginKitArgument(result, "huxerui::Task");
      const bool async = task_result.kind != CXType_Invalid;
      if (receiver && !async) Reject(cursor, "An invocation callback operation must return Task");
      if (async) result = task_result;
      const auto canonical_result = Clang().clang_getCanonicalType(result);
      const bool view = canonical_result.kind == CXType_Record &&
          QualifiedName(Clang().clang_getTypeDeclaration(canonical_result)) == "huxerui::View";
      if (view && (async || receiver || Clang().clang_isConstQualifiedType(canonical_result) ||
                   Clang().clang_isVolatileQualifiedType(canonical_result))) {
        Reject(cursor, "Return View by value as a synchronous extension operation");
      }
      const auto sub_arg = PluginKitArgument(result, "huxerui::pluginkit::Subscription");
      const bool subscription = sub_arg.kind != CXType_Invalid;
      if (subscription && (!async || receiver)) {
        Reject(cursor, "Return Subscription<T> inside a Task on an extension operation");
      }
      const bool method_concurrent = IsConcurrent(cursor);
      if (method_concurrent && (receiver || view)) {
        Reject(cursor, "HPK_CONCURRENT applies only to extension operations");
      }
      Type response;
      std::optional<Type> subscription_value;
      if (view) {
        response = Type{"::huxerui::View", "View"};
      } else if (subscription) {
        const auto canonical_sub = Clang().clang_getCanonicalType(sub_arg);
        auto inner = canonical_sub.kind == CXType_Void ? Type{"void", "void"} : ReadType(sub_arg, cursor, 0);
        response = Type{"::huxerui::pluginkit::Subscription<" + inner.cpp + ">",
                        "Subscription<" + inner.wire + ">"};
        subscription_value = std::move(inner);
      } else if (canonical_result.kind == CXType_Void) {
        response = Type{"void", "void"};
      } else {
        response = ReadType(result, cursor, 0);
      }
      Operation operation{name, std::move(response), {}, async, Clang().clang_CXXMethod_isConst(cursor) != 0,
                          !view && (interface_concurrent || method_concurrent), std::move(subscription_value)};
      bool has_stop_token = false;
      for (int index = 0; index < count; ++index) {
        const auto argument = Clang().clang_Cursor_getArgument(cursor, index);
        auto parameter = ReadParameter(argument, interface, async, receiver, view);
        if (parameter.kind == ParameterKind::StopToken) {
          if (has_stop_token) Reject(argument, "An operation may declare at most one std::stop_token parameter");
          has_stop_token = true;
        }
        operation.parameters.push_back(std::move(parameter));
      }
      operations.push_back(std::move(operation));
    }
    if (!destructor || operations.empty()) Reject(interface, "The interface needs a public virtual destructor and operations");
  }

  Json Describe(std::string_view id, std::uint32_t version) const {
    auto methods = Json::array();
    for (const auto& method : operations) {
      auto parameters = Json::array();
      for (const auto& parameter : method.parameters) {
        const auto kind = parameter.kind == ParameterKind::Stream ? "stream"
            : parameter.kind == ParameterKind::Receiver ? "receiver"
            : parameter.kind == ParameterKind::StopToken ? "stop_token" : "value";
        Json item{{"name", parameter.name}, {"kind", kind}, {"type", parameter.type.wire}};
        if (parameter.reference) item["const_ref"] = true;
        if (parameter.view != BorrowedView::None) item["view"] = true;
        if (!parameter.receiver_schema.empty()) item["schema"] = parameter.receiver_schema;
        parameters.push_back(std::move(item));
      }
      methods.push_back({{"number", methods.size() + 1}, {"name", method.name},
                         {"parameters", std::move(parameters)}, {"response", method.response.wire}});
      if (method.async) methods.back()["async"] = true;
      if (method.is_const) methods.back()["const"] = true;
      if (method.concurrent) methods.back()["concurrent"] = true;
    }
    auto types = Json::array();
    auto enums = Json::array();
    for (const auto& codec : value_codecs) {
      if (codec.enumeration) enums.push_back(DescribeEnum(codec));
      else if (!codec.representation) types.push_back(DescribeRecord(codec));
    }
    Json result{{"id", id}, {"version", version}, {"operations", std::move(methods)}, {"records", std::move(types)}};
    if (!enums.empty()) result["enums"] = std::move(enums);
    return result;
  }

  std::string interface_name;
  std::vector<ValueCodec> value_codecs;
  std::vector<Operation> operations;

private:
  Parameter ReadParameter(CXCursor argument, CXCursor interface, bool async, bool receiver, bool view) {
    auto type = Clang().clang_getCursorType(argument);
    const auto canonical = Clang().clang_getCanonicalType(type);
    if (IsStopToken(canonical)) {
      if (async || receiver || view || Clang().clang_isConstQualifiedType(canonical) ||
          Clang().clang_isVolatileQualifiedType(canonical)) {
        Reject(argument, "Pass std::stop_token by value only on synchronous extension operations");
      }
      return {ParameterKind::StopToken, {"std::stop_token", "stop_token"}, Name(argument), false,
              BorrowedView::None, {}, {}};
    }
    if (IsStringView(canonical)) {
      if (async || Clang().clang_isVolatileQualifiedType(canonical)) {
        Reject(argument, "std::string_view parameters are supported only on synchronous operations");
      }
      return {ParameterKind::Value, {"std::string", "text"}, Name(argument), false,
              BorrowedView::StringView, {}, {}};
    }
    if (IsByteSpan(canonical)) {
      if (async || Clang().clang_isVolatileQualifiedType(canonical)) {
        Reject(argument, "std::span<const std::byte> parameters are supported only on synchronous operations");
      }
      return {ParameterKind::Value, {"::huxerui::Bytes", "bytes"}, Name(argument), false,
              BorrowedView::ByteSpan, {}, {}};
    }
    const auto stream = StreamType(type);
    if (!stream.empty()) {
      if (receiver) Reject(argument, "Invocation callbacks accept only ordinary values");
      if (Clang().clang_isConstQualifiedType(canonical) || Clang().clang_isVolatileQualifiedType(canonical) ||
          stream.starts_with("Async") != (async || view)) {
        Reject(argument, "Pass ordinary streams by value to synchronous calls and async streams to Task or View operations");
      }
      return {ParameterKind::Stream, {stream, stream}, Name(argument), false, BorrowedView::None, {}, {}};
    }

    const auto callback = PluginKitArgument(type, "std::shared_ptr");
    if (callback.kind != CXType_Invalid) {
      const auto declaration = Clang().clang_getTypeDeclaration(Clang().clang_getCanonicalType(callback));
      const auto file = SourceFile(declaration);
      const auto interface_file = SourceFile(interface);
      if (receiver || (!async && !view) || !file || !interface_file || Clang().clang_File_isEqual(file, interface_file) ||
          !Clang().clang_isCursorDefinition(declaration) || !IsRemote(declaration) ||
          Clang().clang_isConstQualifiedType(callback) || Clang().clang_isVolatileQualifiedType(callback)) {
        Reject(argument, "Use a by-value shared_ptr to an HPK_REMOTE callback from a separate header on a Task or View operation");
      }
      const Schema reflected(declaration, definitions_, true);
      const auto shape = reflected.Describe(reflected.interface_name, 1).dump();
      return {ParameterKind::Receiver, {"::" + reflected.interface_name, reflected.interface_name}, Name(argument),
              false, BorrowedView::None, CursorPath(file), Sha256(AsBytes(shape))};
    }

    const auto reference = canonical.kind == CXType_LValueReference;
    if (reference) {
      if (async) Reject(argument, "A Task operation must take its arguments by value");
      type = Clang().clang_getPointeeType(canonical);
      if (!Clang().clang_isConstQualifiedType(type) || Clang().clang_isVolatileQualifiedType(type)) {
        Reject(argument, "A borrowed argument must be a const reference to an ordinary value");
      }
    }
    return {ParameterKind::Value, ReadType(Clang().clang_getUnqualifiedType(type), argument, 0), Name(argument),
            reference, BorrowedView::None, {}, {}};
  }

  std::optional<Type> ReadMapping(CXType canonical, CXCursor origin, unsigned depth) {
    const bool named = canonical.kind == CXType_Record || canonical.kind == CXType_Enum;
    if (!named && (canonical.kind < CXType_Bool || canonical.kind > CXType_LongDouble)) return std::nullopt;
    const auto mapping = std::ranges::find_if(definitions_.codecs, [&](const auto& codec) {
      return Clang().clang_equalTypes(canonical, codec.value);
    });
    if (mapping == definitions_.codecs.end()) return std::nullopt;

    const auto name = Text(Clang().clang_getTypeSpelling(canonical));
    const auto cpp = named ? "::" + name : name;
    const auto found = std::ranges::find(value_codecs, cpp, &ValueCodec::cpp);
    if (found != value_codecs.end()) {
      return Type{cpp, "codec<" + name + "," + found->representation->wire + ">"};
    }

    const auto members = Children(mapping->declaration);
    const auto alias = std::ranges::find_if(members, [](CXCursor member) {
      return (member.kind == CXCursor_TypeAliasDecl || member.kind == CXCursor_TypedefDecl) && Name(member) == "WireType";
    });
    if (alias == members.end()) Reject(origin, "WireCodec for '" + name + "' must declare WireType");
    if (!visiting_.insert(cpp).second) Reject(origin, "Recursive WireCodec for '" + name + "'");
    auto wire = ReadType(Clang().clang_getTypedefDeclUnderlyingType(*alias), origin, depth + 1);
    Type result{cpp, "codec<" + name + "," + wire.wire + ">"};
    value_codecs.push_back({cpp, {}, std::move(wire), std::nullopt});
    visiting_.erase(cpp);
    return result;
  }

  Type ReadType(CXType type, CXCursor origin, unsigned depth) {
    if (depth >= 16) Reject(origin, "The wire type exceeds the nesting limit");
    const auto canonical = Clang().clang_getCanonicalType(type);
    if (Clang().clang_isConstQualifiedType(canonical) || Clang().clang_isVolatileQualifiedType(canonical)) {
      Reject(origin, "Wire values must be unqualified");
    }
    if (auto mapped = ReadMapping(canonical, origin, depth)) return std::move(*mapped);
    if (auto builtin = BuiltinWireType(canonical, definitions_)) return std::move(*builtin);
    const auto declaration = Clang().clang_getTypeDeclaration(canonical);
    const auto name = StandardTemplateName(declaration);

    if (name == "std::monostate") {
      return {"std::monostate", "monostate"};
    }
    if (name == "std::vector" || name == "std::optional") {
      auto element = TemplateTypeArg(type, canonical, 0);
      if (name == "std::vector") {
        const auto allocator = Clang().clang_Type_getTemplateArgumentAsType(canonical, 1);
        if (StandardTemplateName(Clang().clang_getTypeDeclaration(allocator)) != "std::allocator") {
          Reject(origin, "A vector must use the standard allocator");
        }
        if (IsStdByte(element)) {
          return {"::huxerui::Bytes", "bytes"};
        }
      }
      const auto nested = ReadType(element, origin, depth + 1);
      return {name + "<" + nested.cpp + ">", name.substr(5) + "<" + nested.wire + ">"};
    }
    if (name == "std::array") {
      auto element = TemplateTypeArg(type, canonical, 0);
      if (Clang().clang_Cursor_getNumTemplateArguments(declaration) < 2 ||
          Clang().clang_Cursor_getTemplateArgumentKind(declaration, 1) != CXTemplateArgumentKind_Integral) {
        Reject(origin, "Cannot determine std::array extent");
      }
      const auto extent = Clang().clang_Cursor_getTemplateArgumentUnsignedValue(declaration, 1);
      if (extent > MaxArrayItems) Reject(origin, "std::array extent exceeds the wire item limit");
      if (IsStdByte(element)) {
        return {"std::array<std::byte, " + std::to_string(extent) + ">", "bytes[" + std::to_string(extent) + "]"};
      }
      const auto nested = ReadType(element, origin, depth + 1);
      return {"std::array<" + nested.cpp + ", " + std::to_string(extent) + ">",
              "array<" + nested.wire + "," + std::to_string(extent) + ">"};
    }
    if (name == "std::pair") {
      const auto first = ReadType(TemplateTypeArg(type, canonical, 0), origin, depth + 1);
      const auto second = ReadType(TemplateTypeArg(type, canonical, 1), origin, depth + 1);
      return {"std::pair<" + first.cpp + ", " + second.cpp + ">", "pair<" + first.wire + "," + second.wire + ">"};
    }
    if (name == "std::tuple" || name == "std::variant") {
      const int n_ty = Clang().clang_Type_getNumTemplateArguments(type);
      const int n = n_ty >= 0 ? n_ty : Clang().clang_Type_getNumTemplateArguments(canonical);
      if (n < (name == "std::variant" ? 1 : 0) || n > 64) {
        Reject(origin, name + " must have between " + std::string(name == "std::variant" ? "1" : "0") +
                       " and 64 template arguments");
      }
      std::string cpp_args;
      std::string wire_args;
      for (int i = 0; i < n; ++i) {
        const auto item = ReadType(TemplateTypeArg(type, canonical, static_cast<unsigned>(i)), origin, depth + 1);
        if (i != 0) {
          cpp_args += ", ";
          wire_args += ",";
        }
        cpp_args += item.cpp;
        wire_args += item.wire;
      }
      return {name + "<" + cpp_args + ">", name.substr(5) + "<" + wire_args + ">"};
    }
    if (name == "std::map") {
      const auto key_type = TemplateTypeArg(type, canonical, 0);
      const auto val_type = TemplateTypeArg(type, canonical, 1);
      const auto cmp = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 2));
      const auto alloc = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 3));
      const auto cmp_decl = Clang().clang_getTypeDeclaration(cmp);
      const auto cmp_arg = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(cmp, 0));
      if (StandardTemplateName(cmp_decl) != "std::less" ||
          !Clang().clang_equalTypes(cmp_arg, Clang().clang_getCanonicalType(key_type)) ||
          StandardTemplateName(Clang().clang_getTypeDeclaration(alloc)) != "std::allocator") {
        Reject(origin, "std::map must use the default comparator and allocator");
      }
      const auto key = ReadType(key_type, origin, depth + 1);
      const auto val = ReadType(val_type, origin, depth + 1);
      return {"std::map<" + key.cpp + ", " + val.cpp + ">", "map<" + key.wire + "," + val.wire + ">"};
    }
    if (name == "std::unordered_map") {
      const auto key_type = TemplateTypeArg(type, canonical, 0);
      const auto val_type = TemplateTypeArg(type, canonical, 1);
      const auto hash = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 2));
      const auto eq = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 3));
      const auto alloc = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(canonical, 4));
      const auto hash_arg = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(hash, 0));
      const auto eq_arg = Clang().clang_getCanonicalType(Clang().clang_Type_getTemplateArgumentAsType(eq, 0));
      const auto canonical_key = Clang().clang_getCanonicalType(key_type);
      if (StandardTemplateName(Clang().clang_getTypeDeclaration(hash)) != "std::hash" ||
          !Clang().clang_equalTypes(hash_arg, canonical_key) ||
          StandardTemplateName(Clang().clang_getTypeDeclaration(eq)) != "std::equal_to" ||
          !Clang().clang_equalTypes(eq_arg, canonical_key) ||
          StandardTemplateName(Clang().clang_getTypeDeclaration(alloc)) != "std::allocator") {
        Reject(origin, "std::unordered_map must use the default hash, equality comparator, and allocator");
      }
      const auto key = ReadType(key_type, origin, depth + 1);
      const auto val = ReadType(val_type, origin, depth + 1);
      return {"std::unordered_map<" + key.cpp + ", " + val.cpp + ">",
              "unordered_map<" + key.wire + "," + val.wire + ">"};
    }
    if (canonical.kind == CXType_Enum) {
      return ReadEnum(declaration, origin);
    }
    if (canonical.kind == CXType_Record &&
        (declaration.kind == CXCursor_StructDecl || declaration.kind == CXCursor_ClassDecl) &&
        Clang().clang_Cursor_isNull(Clang().clang_getSpecializedCursorTemplate(declaration))) {
      const auto record = QualifiedName(declaration);
      ReadRecord(declaration, record, depth);
      return {"::" + record, record};
    }
    Reject(origin, "Unsupported wire type '" + Text(Clang().clang_getTypeSpelling(type)) + "'");
  }

  Type ReadEnum(CXCursor declaration, CXCursor origin) {
    const auto record = QualifiedName(declaration);
    if (!Clang().clang_isCursorDefinition(declaration) || !Clang().clang_EnumDecl_isScoped(declaration) ||
        record.empty() || record.starts_with("::") || !IsNamedContractScope(declaration)) {
      Reject(origin, "Use a named scoped enum class defined at namespace or public record scope in a shared contract header");
    }
    const auto underlying = Clang().clang_getCanonicalType(Clang().clang_getEnumDeclIntegerType(declaration));
    std::optional<EnumIntegerValue> integer;
    for (std::size_t i = 0; i < EnumIntegerValues.size(); ++i) {
      if (definitions_.enum_integers[i].kind != CXType_Invalid &&
          Clang().clang_equalTypes(underlying, definitions_.enum_integers[i])) {
        integer = EnumIntegerValues[i];
        break;
      }
    }
    if (!integer) {
      Reject(origin, "Scoped enum '" + record + "' must use a fixed-width integer underlying type");
    }
    const auto cpp = "::" + record;
    const auto wire = "enum<" + record + "," + std::string(integer->name) + ">";
    if (std::ranges::find(value_codecs, cpp, &ValueCodec::cpp) != value_codecs.end()) {
      return {cpp, wire};
    }
    EnumCodec codec{"std::" + std::string(integer->name), std::string(integer->name), integer->is_unsigned, {}};
    for (const auto child : Children(declaration)) {
      if (child.kind != CXCursor_EnumConstantDecl) continue;
      if (integer->is_unsigned) {
        codec.values.push_back({Name(child), 0, Clang().clang_getEnumConstantDeclUnsignedValue(child)});
      } else {
        codec.values.push_back({Name(child), Clang().clang_getEnumConstantDeclValue(child), 0});
      }
    }
    if (codec.values.empty()) {
      Reject(origin, "Scoped enum '" + record + "' must declare at least one enumerator");
    }
    value_codecs.push_back({cpp, {}, std::nullopt, std::move(codec)});
    return {cpp, wire};
  }

  void ReadRecord(CXCursor declaration, const std::string& name, unsigned depth) {
    if (!Clang().clang_isCursorDefinition(declaration) || name.empty() || name.starts_with("::") ||
        !IsNamedContractScope(declaration) || Clang().clang_CXXRecord_isAbstract(declaration)) {
      Reject(declaration, "Use a named non-abstract record defined at namespace or public record scope in a shared contract header");
    }
    const auto cpp = "::" + name;
    if (std::ranges::find(value_codecs, cpp, &ValueCodec::cpp) != value_codecs.end()) return;
    if (!visiting_.insert(cpp).second) Reject(declaration, "Recursive records are unsupported");
    ValueCodec record{cpp, {}, std::nullopt, std::nullopt};
    for (const auto cursor : Children(declaration)) {
      if (cursor.kind == CXCursor_CXXAccessSpecifier || Clang().clang_isAttribute(cursor.kind) ||
          cursor.kind == CXCursor_VarDecl || cursor.kind == CXCursor_TypeAliasDecl ||
          cursor.kind == CXCursor_TypedefDecl || cursor.kind == CXCursor_StructDecl ||
          cursor.kind == CXCursor_ClassDecl || cursor.kind == CXCursor_EnumDecl ||
          cursor.kind == CXCursor_FriendDecl || cursor.kind == CXCursor_FunctionTemplate) {
        continue;
      }
      if ((cursor.kind == CXCursor_CXXMethod || cursor.kind == CXCursor_Destructor) &&
          !Clang().clang_CXXMethod_isVirtual(cursor)) {
        continue;
      }
      if (cursor.kind != CXCursor_FieldDecl || Clang().clang_getCXXAccessSpecifier(cursor) != CX_CXXPublic ||
          Clang().clang_Cursor_isBitField(cursor) || Name(cursor).empty()) {
        Reject(cursor, "Aggregate records may contain only named public data fields and non-virtual helpers (no bases, virtuals, or user constructors)");
      }
      record.fields.push_back({Name(cursor), ReadType(Clang().clang_getCursorType(cursor), cursor, depth + 1)});
    }
    value_codecs.push_back(std::move(record));
    visiting_.erase(cpp);
  }

  const WireDefinitions& definitions_;
  std::set<std::string> visiting_;
};

void AppendArgument(std::string& arguments, const std::string& value) {
  if (!arguments.empty()) arguments += ", ";
  arguments += value;
}

std::string ArgumentName(std::size_t index) { return "arg" + std::to_string(index + 1); }

std::string ParameterType(const Parameter& parameter) {
  if (parameter.kind == ParameterKind::StopToken) return "std::stop_token";
  if (parameter.kind == ParameterKind::Receiver) return "std::shared_ptr<" + parameter.type.cpp + ">";
  if (parameter.view == BorrowedView::StringView) return "std::string_view";
  if (parameter.view == BorrowedView::ByteSpan) return "std::span<const std::byte>";
  if (parameter.reference) return "const " + parameter.type.cpp + "&";
  return parameter.type.cpp;
}

std::string Signature(const Operation& operation) {
  const auto& result = operation.response.cpp;
  std::string parameters;
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    AppendArgument(parameters, ParameterType(operation.parameters[i]) + " " + ArgumentName(i));
  }
  return (operation.async ? "Task<" + result + ">" : result) + " " + operation.name +
      "(" + parameters + (operation.is_const ? ") const override" : ") override");
}

std::string PassArgument(const Parameter& parameter, std::size_t index) {
  const auto argument = ArgumentName(index);
  if (parameter.reference || parameter.view != BorrowedView::None || parameter.kind == ParameterKind::StopToken) {
    return argument;
  }
  return "std::move(" + argument + ")";
}

std::string Arguments(const Operation& operation, bool native_binding = false,
                      std::string_view stop_override = {}) {
  std::string arguments;
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    const auto slot = std::to_string(i + 1);
    auto argument = PassArgument(parameter, i);
    if (parameter.kind == ParameterKind::StopToken && !stop_override.empty()) {
      argument = std::string(stop_override);
    } else if (native_binding && parameter.kind == ParameterKind::Stream) {
      const auto factory = parameter.type.cpp.ends_with("InputStream") ? "detail::LocalInput(" : "detail::LocalOutput(";
      const auto owner = operation.async ? "invocation->grants" : "grants";
      argument = std::string(factory) + owner + ", " + slot +
          (operation.async ? ", invocation->execution)" : ")");
    } else if (native_binding && parameter.kind == ParameterKind::Receiver) {
      argument = "detail::LocalReceiver<" + parameter.type.cpp + ">(invocation, " + slot + ")";
    }
    AppendArgument(arguments, argument);
  }
  return arguments;
}

std::string ScopeArguments(const Operation& operation) {
  std::string arguments;
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    const auto slot = std::to_string(i + 1);
    auto argument = PassArgument(parameter, i);
    if (parameter.kind == ParameterKind::Stream) {
      argument = parameter.type.cpp.ends_with("InputStream") ? "streams.AsyncInput(" + slot + ")"
                                                             : "streams.AsyncOutput(" + slot + ")";
    } else if (parameter.kind == ParameterKind::Receiver) {
      argument = "slot" + slot + " ? std::shared_ptr<" + parameter.type.cpp + ">(std::make_shared<Contract<" +
          parameter.type.cpp + ">::Callback>(detail::HostEndpoint(endpoint, slot" + slot + "))) : std::shared_ptr<" +
          parameter.type.cpp + ">{}";
    }
    AppendArgument(arguments, argument);
  }
  return arguments;
}

std::string CaptureArguments(const Operation& operation, bool worker) {
  std::string captures;
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    if (parameter.kind == ParameterKind::Value) {
      const auto name = ArgumentName(i);
      AppendArgument(captures, name + " = std::move(" + name + ")");
    } else if (worker && parameter.kind == ParameterKind::Receiver) {
      AppendArgument(captures, "slot" + std::to_string(i + 1));
    }
  }
  return captures;
}

void EmitOperationDocumentation(std::ostream& out, const Operation& operation, std::string_view action) {
  if (operation.ReturnsView()) {
    out << "  /// @brief Obtains the view published by " << operation.name << "().\n";
  } else if (operation.ReturnsSubscription()) {
    out << "  /// @brief Opens a headless subscription via " << operation.name << "() when the Task runs.\n";
  } else {
    out << "  /// @brief " << action << " " << operation.name << "()"
        << (operation.async ? " when the Task runs.\n" : " synchronously.\n");
  }
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    out << "  /// @param " << ArgumentName(i) << " ";
    switch (parameter.kind) {
      case ParameterKind::Value:
        if (operation.ReturnsView()) out << "Value supplied to the view factory.\n";
        else out << (operation.async ? "Value owned by the returned Task.\n"
                                      : parameter.reference ? "Value borrowed until the call returns.\n"
                                                            : "Value passed to the implementation.\n");
        break;
      case ParameterKind::Stream:
        if (operation.ReturnsView() || operation.ReturnsSubscription()) {
          out << (parameter.type.cpp.ends_with("InputStream") ? "Source available for the lifetime of the scope.\n"
                                                             : "Destination to close when the scope finishes writing.\n");
        } else {
          out << (parameter.type.cpp.ends_with("InputStream") ? "Source granted for this invocation.\n"
                                                             : "Destination to close before returning.\n");
        }
        break;
      case ParameterKind::Receiver:
        out << ((operation.ReturnsView() || operation.ReturnsSubscription())
                    ? "Optional host object available for the lifetime of the scope.\n"
                    : "Optional host object granted for this invocation.\n");
        break;
      case ParameterKind::StopToken:
        out << "Cooperative cancellation token for this synchronous call.\n";
        break;
    }
  }
  if (operation.ReturnsView()) {
    out << "  /// @return View to mount while the extension handle is alive.\n";
  } else if (operation.ReturnsSubscription()) {
    out << "  /// @return Lazy Task yielding a revocable Subscription handle.\n";
  } else if (operation.async) {
    out << (operation.response.cpp == "void" ? "  /// @return Lazy Task that completes when the operation finishes.\n"
                                             : "  /// @return Lazy Task yielding the operation's result.\n");
  } else if (operation.response.cpp != "void") {
    out << "  /// @return Result returned by the published operation.\n";
  }
}

void EmitGrants(std::ostream& out, const Operation& operation, std::string_view indent = "    ",
                std::size_t max_active = 1) {
  out << indent << "auto grants = std::make_shared<detail::CallGrants>(" << operation.parameters.size();
  if (max_active > 1) out << ", " << max_active;
  out << ");\n";
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto name = ArgumentName(i);
    const auto slot = i + 1;
    switch (operation.parameters[i].kind) {
      case ParameterKind::Value:
      case ParameterKind::StopToken:
        break;
      case ParameterKind::Stream:
        out << indent << "grants->Add(" << slot << ", std::move(" << name << "));\n";
        break;
      case ParameterKind::Receiver:
        out << indent << "const std::uint32_t slot" << slot << " = " << name << " ? " << slot << "u : 0u;\n"
            << indent << "if (slot" << slot << ") detail::GrantReceiver(*grants, slot" << slot << ", std::move(" << name << "));\n";
        break;
    }
  }
}

void EmitWriteArguments(std::ostream& out, const Operation& operation, std::string_view type, std::string_view indent) {
  out << indent << "detail::Writer writer;\n" << indent << "writer.Array(" << operation.WireParameterCount() << ");\n";
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    const auto slot = i + 1;
    switch (parameter.kind) {
      case ParameterKind::Value: {
        const auto codec_type = parameter.view == BorrowedView::StringView ? std::string("std::string_view")
            : parameter.view == BorrowedView::ByteSpan ? std::string("std::span<const std::byte>")
            : parameter.type.cpp;
        out << indent << "detail::Codec<" << codec_type << ", " << type << ">::Write(writer, " << ArgumentName(i) << ");\n";
        break;
      }
      case ParameterKind::Stream:
        out << indent << "detail::Codec<std::uint32_t>::Write(writer, " << slot << ");\n";
        break;
      case ParameterKind::Receiver:
        out << indent << "if (slot" << slot << ") detail::Codec<std::uint32_t>::Write(writer, slot" << slot << ");\n"
            << indent << "else writer.Byte(0xf6);\n";
        break;
      case ParameterKind::StopToken:
        break;
    }
  }
}

void EmitReadArguments(std::ostream& out, const Operation& operation, std::string_view type,
                       bool emit_sync_stream_scope = true) {
  const bool scoped = operation.ReturnsView() || operation.ReturnsSubscription();
  out << "        detail::Reader reader(payload);\n"
      << "        reader.Record(" << operation.WireParameterCount() << ");\n";
  if (operation.HasStreams()) {
    out << "        const detail::WorkerStreams streams(" << (scoped ? "endpoint" : "invocation") << ");\n";
  }
  // Decode in declaration order before entering the C++ call, whose argument evaluation order can differ.
  for (std::size_t i = 0; i < operation.parameters.size(); ++i) {
    const auto& parameter = operation.parameters[i];
    if (parameter.kind == ParameterKind::StopToken) continue;
    const auto read_slot = "detail::ReadSlot(reader, " + std::to_string(i + 1) + ")";
    out << "        auto " << ArgumentName(i) << " = ";
    switch (parameter.kind) {
      case ParameterKind::Value:
        out << "detail::Codec<" << parameter.type.cpp << ", " << type << ">::Read(reader)";
        break;
      case ParameterKind::Stream: {
        const auto prefix = (operation.async || operation.ReturnsView()) ? "streams.Async" : "streams.";
        out << prefix << (parameter.type.cpp.ends_with("InputStream") ? "Input(" : "Output(") << read_slot << ")";
        break;
      }
      case ParameterKind::Receiver:
        out << "reader.TakeNull() ? nullptr : std::make_shared<Contract<" << parameter.type.cpp
            << ">::Callback>(detail::HostEndpoint(" << (scoped ? "endpoint" : "invocation")
            << ", " << read_slot << "))";
        break;
      case ParameterKind::StopToken:
        break;
    }
    out << ";\n";
  }
  out << "        reader.Finish();\n";
  if (emit_sync_stream_scope && operation.HasStreams() && !operation.async && !operation.ReturnsView()) {
    out << "        const detail::SynchronousStreamScope scope(streams.Owner());\n";
  }
}

void EmitAsyncCallback(std::ostream& out, const Operation& operation, std::string_view type) {
  out << ", &" << type << "::" << operation.name;
  const auto arguments = Arguments(operation);
  if (!arguments.empty()) out << ", " << arguments;
  out << ");\n";
}

void EmitExtension(std::ostream& out, const Schema& schema, std::string_view type) {
  out << "/// @brief Adapts the published interface to its installed execution mode.\n"
      << "///\n"
      << "/// Call through ExtensionHandle on the owning HuxerUI application thread. In-process calls use\n"
      << "/// the native C++ implementation. Worker calls use IPC.\n"
      << "/// @see PluginManager::CreateExtension()\n"
      << "class Contract<" << type << ">::Extension final : public " << type << " {\npublic:\n"
      << "  /// @brief Binds the interface adapter to the handle's invocation target.\n"
      << "  /// @param target Target created by PluginManager for the approved execution mode.\n"
      << "  explicit Extension(std::shared_ptr<detail::ExtensionTarget> target) : target_(std::move(target)) {}\n\n";
  for (std::size_t i = 0; i < schema.operations.size(); ++i) {
    const auto& operation = schema.operations[i];
    const auto& result = operation.response.cpp;
    const auto grants = operation.HasGrants() ? "std::move(grants)" : "nullptr";
    EmitOperationDocumentation(out, operation, "Invokes the extension's");
    if (operation.ReturnsView()) {
      out << "  /// @note A worker view connects on mount and displays startup or disconnect errors in the view.\n"
          << "  /// Remove an in-process view before releasing the handle or stopping its package.\n"
          << "  /// @throws Error With Closed, Busy, DeadlineExceeded, or PluginFailed during in-process creation,\n"
          << "  /// or PayloadTooLarge if the worker arguments exceed the wire limit.\n";
    } else {
      out << "  /// @throws Error With Closed for a released or retired target, DeadlineExceeded if its time budget\n"
          << "  /// expires, or PluginFailed if the implementation fails.\n"
          << "  /// @throws Error With WorkerExited if the worker exits, Protocol for a malformed exchange, or\n"
          << "  /// PayloadTooLarge if the encoded request or result exceeds a wire limit.\n";
    }
    if (operation.async) {
      out << "  /// @note Cancellation requests cooperative stop in both execution modes; an unresponsive worker\n"
          << "  /// is retired after the grace period. Invocation grants are revoked immediately.\n";
    } else if (!operation.ReturnsView()) {
      out << "  /// @throws Error With Busy if the extension handle has another active invocation, or CallbackUnavailable\n"
          << "  /// if a synchronous worker call on the host application thread attempts to call a host service.\n"
          << "  /// @note A synchronous worker call blocks until its reply or failure. The in-process time budget\n"
          << "  /// is checked at call boundaries.\n";
    }
    out << "  " << Signature(operation) << " {\n";
    if (operation.ReturnsView()) {
      out << "    if (target_->Mode() == ExecutionMode::InProcess) {\n";
      if (operation.HasGrants()) {
        EmitGrants(out, operation, "      ");
        out << "      auto scope_grants = std::make_shared<detail::CallbackScopeGrants>(std::move(grants));\n"
            << "      auto endpoint = target_->CreateLocalViewScope(std::move(scope_grants));\n";
        if (operation.HasStreams()) out << "      const detail::WorkerStreams streams(endpoint);\n";
        out << "      auto view = detail::InvokeLocalSync<::huxerui::View>(*target_, [&](void* object) {\n"
            << "        return static_cast<" << type << "*>(object)->" << operation.name << "("
            << ScopeArguments(operation) << ");\n      });\n"
            << "      return detail::BindLocalExtensionView(target_, std::move(view), std::move(endpoint));\n    }\n";
      } else {
        out << "      auto view = detail::InvokeLocalSync<::huxerui::View>(*target_, [&](void* object) {\n"
            << "        return static_cast<" << type << "*>(object)->" << operation.name << "("
            << Arguments(operation) << ");\n      });\n"
            << "      return detail::BindLocalExtensionView(target_, std::move(view));\n    }\n";
      }
      if (operation.HasGrants()) {
        out << "    std::vector<std::shared_ptr<void>> receivers;\n";
        for (std::size_t parameter = 0; parameter < operation.parameters.size(); ++parameter) {
          if (operation.parameters[parameter].kind == ParameterKind::Receiver) {
            out << "    receivers.push_back(" << ArgumentName(parameter) << ");\n";
          }
        }
        EmitGrants(out, operation);
        if (operation.HasStreams()) out << "    receivers.push_back(grants);\n";
      }
      EmitWriteArguments(out, operation, type, "    ");
      out << "    return detail::MakeRemoteExtensionView(target_, " << i + 1 << ", std::move(writer).Finish(), "
          << grants << (operation.HasGrants() ? ", std::move(receivers)" : "") << ");\n  }\n\n";
      continue;
    }
    if (operation.ReturnsSubscription()) {
      const auto& sub_value = operation.subscription_value->cpp;
      if (operation.HasGrants()) EmitGrants(out, operation);
      out << "    if (target_->Mode() == ExecutionMode::InProcess) {\n"
          << "      return detail::OpenLocalSubscription<" << sub_value << ">(target_, ["
          << CaptureArguments(operation, true) << "](void* object, [[maybe_unused]] std::shared_ptr<detail::ScopeEndpoint> endpoint) mutable {\n";
      if (operation.HasStreams()) out << "        const detail::WorkerStreams streams(endpoint);\n";
      out << "        return static_cast<" << type << "*>(object)->" << operation.name << "("
          << ScopeArguments(operation) << ");\n"
          << "      }, " << grants << (operation.concurrent ? ", true" : "") << ");\n"
          << "    }\n"
          << "    return detail::OpenRemoteSubscription<" << sub_value << ", " << type << ">(target_, " << i + 1 << ", ["
          << CaptureArguments(operation, true) << "] {\n";
      EmitWriteArguments(out, operation, type, "      ");
      out << "      return std::move(writer).Finish();\n    }, " << grants
          << (operation.concurrent ? ", true" : "") << ");\n  }\n\n";
      continue;
    }
    if (operation.HasGrants()) EmitGrants(out, operation);
    out << "    if (target_->Mode() == ExecutionMode::InProcess) {\n";
    const auto call = "static_cast<" + std::string(type) + "*>(object)->" + operation.name +
        "(" + Arguments(operation, true) + ")";
    if (operation.async) {
      out << "      return detail::InvokeLocal<" << result << ">(target_, [" << CaptureArguments(operation, false)
          << "](void* object, [[maybe_unused]] std::shared_ptr<detail::LocalInvocation> invocation";
      if (result != "void") out << ", auto result";
      out << ") mutable {\n";
      if (result == "void") out << "        return " << call << ";\n";
      else out << "        return detail::StoreLocalResult<" << result << ">(" << call << ", result);\n";
      out << "      }, " << grants << (operation.concurrent ? ", true" : "") << ");\n";
    } else {
      const bool background_sync = operation.concurrent || operation.HasStopToken();
      out << "      return detail::InvokeLocalSync<" << result << ">(*target_, [&](void* object) {\n"
          << "        return " << call << ";\n"
          << "      }, " << (operation.HasGrants() ? "grants" : "nullptr")
          << ", " << (operation.concurrent ? "true" : "false")
          << ", " << operation.StopTokenArgument()
          << ", " << (background_sync ? "true" : "false") << ");\n";
    }
    out << "    }\n";
    if (operation.async) {
      out << "    return detail::InvokeWorker<" << result << ", " << type << ">(target_, " << i + 1 << ", ["
          << CaptureArguments(operation, true) << "] {\n";
      EmitWriteArguments(out, operation, type, "      ");
      out << "      return std::move(writer).Finish();\n    }, " << grants
          << (operation.concurrent ? ", true" : "") << ");\n";
    } else {
      EmitWriteArguments(out, operation, type, "    ");
      out << "    return detail::DecodeResult<" << result << ", " << type << ">(target_->CallWorkerSync(" << i + 1
          << ", std::move(writer).Finish(), " << grants
          << ", " << (operation.concurrent ? "true" : "false")
          << ", " << operation.StopTokenArgument() << "));\n";
    }
    out << "  }\n\n";
  }
  out << "private:\n  std::shared_ptr<detail::ExtensionTarget> target_;\n};\n\n";
}

void EmitCallback(std::ostream& out, const Schema& schema, std::string_view type) {
  out << "/// @brief Typed callback object scoped to a plugin invocation, mounted view, or headless subscription.\n"
      << "///\n"
      << "/// Await operations from the owning invocation, a mounted view's composition task scope, or a coroutine\n"
      << "/// started with SubscriptionContext::Launch(). Grants expire when the invocation or scope closes.\n"
      << "class Contract<" << type << ">::Callback final : public " << type << " {\npublic:\n"
      << "  /// @brief Binds a callback proxy to its worker invocation or retained scope endpoint.\n"
      << "  /// @param worker Host endpoint for the owning invocation, mounted view, or headless subscription.\n"
      << "  explicit Callback(detail::HostEndpoint worker) : worker_(worker) {}\n\n"
      << "  /// @brief Binds an in-process callback to its invocation and parameter slot.\n"
      << "  /// @param local Weak reference to the invocation that owns the host object.\n"
      << "  /// @param slot One-based position of the argument in that call.\n"
      << "  Callback(std::weak_ptr<detail::LocalInvocation> local, std::uint32_t slot) : local_(std::move(local)), slot_(slot) {}\n\n";
  for (std::size_t i = 0; i < schema.operations.size(); ++i) {
    const auto& operation = schema.operations[i];
    EmitOperationDocumentation(out, operation, "Calls the host object's");
    out << "  /// @throws Error With ReceiverClosed or Closed if the callback's scope has expired.\n"
        << "  " << Signature(operation) << " {\n"
        << "    return detail::InvokeReceiver<" << operation.response.cpp << ", " << type << ">(local_, slot_, worker_, " << i + 1;
    EmitAsyncCallback(out, operation, type);
    out << "  }\n\n";
  }
  out << "private:\n  std::optional<detail::HostEndpoint> worker_;\n  std::weak_ptr<detail::LocalInvocation> local_;\n"
      << "  std::uint32_t slot_ = 0;\n};\n\n";
}

void EmitValueCodec(std::ostream& out, const ValueCodec& codec, std::string_view type) {
  out << "template<>\nstruct Codec<" << codec.cpp << ", " << type << ">";
  if (codec.representation) {
    out << " : MappedCodec<" << codec.cpp << ", " << type << ", " << codec.representation->cpp << "> {};\n\n";
    return;
  }
  if (codec.enumeration) {
    const auto& enumeration = *codec.enumeration;
    out << " {\n"
        << "  static bool IsValid(" << enumeration.underlying_cpp << " raw) noexcept {\n"
        << "    switch (raw) {\n";
    if (enumeration.is_unsigned) {
      std::set<std::uint64_t> seen;
      for (const auto& item : enumeration.values) {
        if (seen.insert(item.unsigned_value).second) {
          out << "      case static_cast<" << enumeration.underlying_cpp << ">(" << item.unsigned_value << "ULL):\n";
        }
      }
    } else {
      std::set<std::int64_t> seen;
      for (const auto& item : enumeration.values) {
        if (seen.insert(item.signed_value).second) {
          if (item.signed_value == (std::numeric_limits<std::int64_t>::min)()) {
            out << "      case static_cast<" << enumeration.underlying_cpp
                << ">((std::numeric_limits<std::int64_t>::min)()):\n";
          } else {
            out << "      case static_cast<" << enumeration.underlying_cpp << ">(" << item.signed_value << "LL):\n";
          }
        }
      }
    }
    out << "        return true;\n"
        << "      default:\n"
        << "        return false;\n"
        << "    }\n"
        << "  }\n\n"
        << "  static void Write(Writer& writer, " << codec.cpp << " value) {\n"
        << "    const auto raw = static_cast<" << enumeration.underlying_cpp << ">(value);\n"
        << "    if (!IsValid(raw)) throw Error(ErrorCode::InvalidArgument, \"Enum value is not declared in the contract\");\n"
        << "    Codec<" << enumeration.underlying_cpp << ", " << type << ">::Write(writer, raw);\n"
        << "  }\n\n"
        << "  static " << codec.cpp << " Read(Reader& reader) {\n"
        << "    const auto raw = Codec<" << enumeration.underlying_cpp << ", " << type << ">::Read(reader);\n"
        << "    if (!IsValid(raw)) throw Error(ErrorCode::Protocol, \"Received undeclared enum value for the contract\");\n"
        << "    return static_cast<" << codec.cpp << ">(raw);\n"
        << "  }\n};\n\n";
    return;
  }
  out << " {\n"
      << "  static void Write(Writer& writer, const " << codec.cpp << "& value) {\n"
      << "    writer.Array(" << codec.fields.size() << ");\n";
  if (codec.fields.empty()) out << "    (void)value;\n";
  for (const auto& field : codec.fields) {
    out << "    Codec<" << field.type.cpp << ", " << type << ">::Write(writer, value." << field.name << ");\n";
  }
  out << "  }\n\n  static " << codec.cpp << " Read(Reader& reader) {\n"
      << "    reader.Record(" << codec.fields.size() << ");\n    return {";
  for (std::size_t i = 0; i < codec.fields.size(); ++i) {
    if (i != 0) out << ", ";
    out << "Codec<" << codec.fields[i].type.cpp << ", " << type << ">::Read(reader)";
  }
  out << "};\n  }\n};\n\n";
}

void EmitBinding(std::ostream& out, const Schema& schema, std::string_view id, std::uint32_t version,
                 std::string_view fingerprint) {
  const auto type = "::" + schema.interface_name;
  if (!schema.value_codecs.empty()) {
    out << "\nnamespace huxerui::pluginkit::detail {\n\n";
    for (const auto& codec : schema.value_codecs) EmitValueCodec(out, codec, type);
    out << "} // namespace huxerui::pluginkit::detail\n";
  }
  out << "\nnamespace huxerui::pluginkit {\n\n"
      << "/// @brief Generated contract identity and operation dispatcher for " << schema.interface_name << ".\n"
      << "template<>\nstruct Contract<" << type << "> {\n"
      << "  /// Exact contract identifier, version, and schema fingerprint used by the host and plugin.\n"
      << "  static constexpr ContractInfo Info{\"" << id << "\", " << version << ", \"" << fingerprint << "\"};\n\n"
      << "  /// Generated implementation used by ExtensionHandle.\n"
      << "  class Extension;\n";
  const auto host_service = std::ranges::none_of(schema.operations, [](const auto& operation) {
    return operation.HasReceivers() || operation.ReturnsView() || operation.ReturnsSubscription() ||
           operation.HasStopToken() || operation.concurrent || (!operation.async && operation.HasStreams());
  });
  const auto receiver_contract = std::ranges::none_of(schema.operations, [](const auto& operation) {
    return !operation.async || operation.HasGrants() || operation.HasStopToken() ||
           operation.ReturnsView() || operation.ReturnsSubscription();
  });
  if (host_service) {
    out << "  /// This interface can be registered as a host service.\n"
        << "  static constexpr bool HostService = true;\n";
  }
  if (receiver_contract) {
    out << "  /// Generated implementation of a host object granted to an invocation, mounted view, or subscription.\n"
        << "  class Callback;\n";
  }
  out << "\n"
      << "  /// @brief Invokes the selected operation, attaches a worker view factory, or opens a subscription.\n"
      << "  /// @param implementation Instance that implements the interface. Keep it alive while the operation,\n"
      << "  /// mounted view, or subscription is active.\n"
      << "  /// @param operation Operation number from the published contract.\n"
      << "  /// @param payload Encoded arguments or view bootstrap data owned by the Task.\n"
      << "  /// @param invocation Worker call identity used to bind the caller's callback and stream grants.\n"
      << "  /// @return Lazy Task yielding the encoded result or handshake value. Void operations and views return empty.\n"
      << "  /// @throws Error With Protocol for an unknown operation or invalid payload, or PayloadTooLarge\n"
      << "  /// if a wire limit is exceeded. Failures from the implementation also propagate.\n"
      << "  static Task<Bytes> Dispatch(" << type << "& implementation, std::uint32_t operation, Bytes payload,\n"
      << "                              [[maybe_unused]] detail::HostInvocation invocation) {\n"
      << "    switch (operation) {\n";
  for (std::size_t i = 0; i < schema.operations.size(); ++i) {
    const auto& operation = schema.operations[i];
    out << "      case " << i + 1 << ": {\n";
    if (operation.ReturnsView()) {
      out << "        detail::Reader connection(payload);\n"
          << "        connection.Record(2);\n"
          << "        auto address = connection.Text();\n"
          << "        auto arguments = connection.Blob();\n"
          << "        connection.Finish();\n"
          << "        co_await detail::AttachRemoteExtensionView(invocation, std::move(address),\n"
          << "            [&implementation, payload = std::move(arguments)]([[maybe_unused]] auto endpoint) {\n";
      EmitReadArguments(out, operation, type);
      out << "        return implementation." << operation.name << "(" << Arguments(operation) << ");\n"
          << "            });\n"
          << "        co_return Bytes{};\n      }\n";
      continue;
    }
    if (operation.ReturnsSubscription()) {
      const auto& sub_value = operation.subscription_value->cpp;
      out << "        co_return co_await detail::DispatchWorkerSubscription<" << sub_value << ", " << type
          << ">(invocation,\n"
          << "            [&implementation, payload = std::move(payload)]([[maybe_unused]] std::shared_ptr<detail::ScopeEndpoint> endpoint) mutable {\n";
      EmitReadArguments(out, operation, type);
      out << "        return implementation." << operation.name << "(" << Arguments(operation) << ");\n"
          << "            });\n      }\n";
      continue;
    }
    const bool returns_value = operation.response.cpp != "void";
    if (!operation.async && (operation.concurrent || operation.HasStopToken())) {
      EmitReadArguments(out, operation, type, false);
      std::string captures = "&implementation, invocation";
      if (operation.HasStreams()) captures += ", streams";
      for (std::size_t p = 0; p < operation.parameters.size(); ++p) {
        if (operation.parameters[p].kind == ParameterKind::StopToken) continue;
        const auto name = ArgumentName(p);
        captures += ", " + name + " = std::move(" + name + ")";
      }
      out << "        co_return co_await detail::RunPluginWorker([" << captures << "](std::stop_token stop) mutable -> Bytes {\n"
          << "          const detail::SynchronousInvocationScope sync_scope(invocation, stop);\n";
      if (operation.HasStreams()) out << "          const detail::SynchronousStreamScope scope(streams.Owner());\n";
      out << "          ";
      if (returns_value) out << "auto result = ";
      out << "implementation." << operation.name << "(" << Arguments(operation, false, "stop") << ");\n"
          << "          return ";
      if (returns_value) out << "detail::Encode<" << type << ">(result)";
      else out << "Bytes{}";
      out << ";\n        });\n      }\n";
      continue;
    }
    EmitReadArguments(out, operation, type);
    if (!operation.async) {
      out << "        const detail::SynchronousInvocationScope sync_scope(invocation);\n";
    }
    out << "        ";
    if (returns_value) out << "auto result = ";
    if (operation.async) out << "co_await ";
    out << "implementation." << operation.name << "(" << Arguments(operation) << ");\n"
        << "        co_return ";
    if (returns_value) out << "detail::Encode<" << type << ">(result)";
    else out << "Bytes{}";
    out << ";\n      }\n";
  }
  out << "      default: throw Error(ErrorCode::Protocol, \"Unknown contract operation\");\n"
      << "    }\n"
      << "  }\n};\n\n";

  EmitExtension(out, schema, type);
  if (receiver_contract) EmitCallback(out, schema, type);
  if (host_service) {
    out << "/// @brief Calls a granted host service through its published C++ interface.\n"
        << "///\n"
        << "/// Task methods resolve the current plugin invocation, mounted view, or headless subscription and check\n"
        << "/// the package's service grant. Synchronous methods require a synchronous invocation (in-process, or\n"
        << "/// from a background thread in worker mode).\n"
        << "/// @see GetService(), PluginManager::ProvideService()\n"
        << "template<>\nclass ServiceHandle<" << type << "> final : public " << type << " {\npublic:\n"
        << "  /// @brief Exposes the service methods for ordinary member access.\n"
        << "  /// @return Borrowed pointer to this adapter, valid for the lifetime of the handle.\n"
        << "  ServiceHandle* operator->() noexcept { return this; }\n\n";
    for (std::size_t i = 0; i < schema.operations.size(); ++i) {
      const auto& operation = schema.operations[i];
      const auto& result = operation.response.cpp;
      EmitOperationDocumentation(out, operation, "Calls the host service's");
      if (operation.async) {
        out << "  /// @throws Error With ServiceUnavailable outside a managed invocation, mounted view, or subscription.\n";
      } else {
        out << "  /// @throws Error With ServiceUnavailable outside a synchronous invocation, or CallbackUnavailable if called\n"
            << "  /// from a managed plugin Task or from a worker synchronous call on the host application thread.\n";
      }
      out << "  /// @throws Error With ServiceDenied without a grant, or ContractMismatch for a different contract.\n";
      out << "  " << Signature(operation) << " {\n";
      if (operation.async && operation.HasStreams()) {
        // Pack value arguments into one shared tuple so the remote-encode and local-dispatch lambdas do not double-move.
        EmitGrants(out, operation, "    ", operation.parameters.size());
        std::string tuple_types;
        std::string tuple_values;
        std::vector<std::size_t> value_indices(operation.parameters.size(), 0);
        std::size_t value_count = 0;
        for (std::size_t p = 0; p < operation.parameters.size(); ++p) {
          if (operation.parameters[p].kind == ParameterKind::Value) {
            value_indices[p] = value_count++;
            AppendArgument(tuple_types, operation.parameters[p].type.cpp);
            AppendArgument(tuple_values, "std::move(" + ArgumentName(p) + ")");
          }
        }
        const std::string capture = value_count ? "args" : "";
        if (value_count) {
          out << "    auto args = std::make_shared<std::tuple<" << tuple_types << ">>(" << tuple_values << ");\n";
        }
        out << "    return detail::InvokeServiceWithStreams<" << result << ", " << type << ">(" << i + 1 << ", ["
            << capture << "] {\n"
            << "      detail::Writer writer;\n"
            << "      writer.Array(" << operation.parameters.size() << ");\n";
        for (std::size_t p = 0; p < operation.parameters.size(); ++p) {
          const auto& parameter = operation.parameters[p];
          if (parameter.kind == ParameterKind::Value) {
            out << "      detail::Codec<" << parameter.type.cpp << ", " << type << ">::Write(writer, std::get<"
                << value_indices[p] << ">(*args));\n";
          } else {
            out << "      detail::Codec<std::uint32_t>::Write(writer, " << p + 1 << ");\n";
          }
        }
        out << "      return std::move(writer).Finish();\n"
            << "    }, [" << capture << "](" << type << "& target, const std::shared_ptr<detail::CallGrants>& stream_grants,\n"
            << "        const detail::TaskExecution& execution) {\n"
            << "      return target." << operation.name << "(";
        for (std::size_t p = 0; p < operation.parameters.size(); ++p) {
          if (p != 0) out << ", ";
          const auto& parameter = operation.parameters[p];
          if (parameter.kind == ParameterKind::Value) {
            out << "std::move(std::get<" << value_indices[p] << ">(*args))";
          } else {
            out << (parameter.type.cpp.ends_with("InputStream") ? "detail::LocalServiceInput(" : "detail::LocalServiceOutput(")
                << "stream_grants, " << p + 1 << ", execution)";
          }
        }
        out << ");\n    }, std::move(grants));\n";
      } else if (operation.async) {
        out << "    return detail::InvokeService<" << result << ", " << type << ">(" << i + 1;
        EmitAsyncCallback(out, operation, type);
      } else {
        out << "    return detail::InvokeServiceSync<" << result << ", " << type << ">(" << i + 1 << ", [&] {\n";
        EmitWriteArguments(out, operation, type, "      ");
        out << "      return std::move(writer).Finish();\n"
            << "    }, [&](" << type << "& target) { return target." << operation.name << "(" << Arguments(operation)
            << "); });\n";
      }
      out << "  }\n\n";
    }
    out << "};\n\n";
  }
  out << "} // namespace huxerui::pluginkit\n";
}

std::string EmitHost(std::string_view bindings) {
  std::ostringstream out;
  out << "#pragma once\n\n"
      << "/// @file\n/// @brief Generated host entry point for the published plugin contract.\n"
      << "///\n/// Include this header to register the contract with PluginManager and create typed handles.\n\n"
      << "#include \"" << bindings << "\"\n#include <huxerui/pluginkit.h>\n";
  return out.str();
}

std::vector<std::string> CompilerArguments(const fs::path& base, std::span<const fs::path> options) {
  const auto& clang = Clang();
  std::vector<std::string> arguments{
      PathText(clang.executable), "-x", "c++", "-std=c++20", "--target=" HPK_CLANG_TARGET,
      "-resource-dir=" + PathText(clang.resource_directory), "-DHPK_GENERATOR=1", "-I" + PathText(base)};
#if defined(__APPLE__)
  const bool supplied_sysroot = std::ranges::any_of(options, [](const auto& option) {
    return PathText(option).starts_with("--sysroot") || PathText(option).starts_with("-isysroot");
  });
  if (!supplied_sysroot) {
    arguments.emplace_back("-isysroot");
    arguments.push_back(PathText(AppleSdk()));
  }
#endif
  for (const auto& option : options) arguments.push_back(PathText(option));
  return arguments;
}

void CheckDiagnostics(CXTranslationUnit unit, const std::string& path) {
  bool failed = false;
  for (unsigned i = 0; i < Clang().clang_getNumDiagnostics(unit); ++i) {
    const auto diagnostic = Clang().clang_getDiagnostic(unit, i);
    if (Clang().clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
      std::cerr << Text(Clang().clang_formatDiagnostic(diagnostic, Clang().clang_defaultDiagnosticDisplayOptions())) << '\n';
      failed = true;
    }
    Clang().clang_disposeDiagnostic(diagnostic);
  }
  if (failed) throw Error(ErrorCode::InvalidArgument, "Clang rejected " + path);
}

using SdkHeaders = std::map<fs::path, fs::path>;

SdkHeaders ReadSdkHeaders(const fs::path& base, const fs::path& list) {
  std::ifstream input(list);
  if (!input) throw Error(ErrorCode::Io, "Cannot read SDK header list " + PathText(list));
  SdkHeaders headers;
  for (std::string name; std::getline(input, name);) {
    if (name.ends_with('\r')) name.pop_back();
    if (name.empty()) continue;
    const fs::path path(std::u8string(name.begin(), name.end()));
    const auto source = fs::canonical(base / path);
    auto published = source.lexically_relative(base);
    if (published.empty() || *published.begin() == ".." || published == ".") {
      throw Error(ErrorCode::InvalidArgument, "SDK header " + PathText(source) + " is outside " + PathText(base));
    }
    headers.try_emplace(source, std::move(published));
  }
  if (input.bad()) throw Error(ErrorCode::Io, "Cannot read SDK header list " + PathText(list));
  return headers;
}

struct SdkFile {
  fs::path source;
  std::string contents;
};

struct SdkPathLess {
  bool operator()(const fs::path& left, const fs::path& right) const noexcept {
#if defined(_WIN32)
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
    return left < right;
#endif
  }
};

using SdkFiles = std::map<fs::path, SdkFile, SdkPathLess>;

[[noreturn]] void RejectSdkPath(const fs::path& path, const fs::path& first, const fs::path& second) {
  throw Error(ErrorCode::InvalidArgument,
              "SDK path " + PathText(path) + " conflicts between " + PathText(first) + " and " + PathText(second));
}

void AddSdkFile(SdkFiles& files, const fs::path& path, const fs::path& source, std::string contents) {
  const auto [existing, inserted] = files.try_emplace(path, source, std::move(contents));
  if (!inserted) RejectSdkPath(path, existing->second.source, source);
}

void GenerateHeader(CXIndex index, const fs::path& header, const fs::path& relative, const SdkHeaders& headers,
                    std::span<const char* const> arguments, SdkFiles& files) {
  const auto path = PathText(header);
  const auto source = ReadFileBytes(header, 1024 * 1024);
  const auto text = AsText(source);
  AddSdkFile(files, relative, header, std::string(text));
  if (text.empty()) return;

  // Each header gets its own translation unit so WireCodec uses that header's include graph.
  CXUnsavedFile input{path.c_str(), text.data(), static_cast<unsigned long>(text.size())};
  CXTranslationUnit raw = nullptr;
  constexpr auto flags = CXTranslationUnit_SkipFunctionBodies | CXTranslationUnit_KeepGoing |
      CXTranslationUnit_DetailedPreprocessingRecord;
  const auto status = Clang().clang_parseTranslationUnit2FullArgv(index, path.c_str(), arguments.data(),
      static_cast<int>(arguments.size()), &input, 1, flags, &raw);
  std::unique_ptr<std::remove_pointer_t<CXTranslationUnit>, decltype(&::clang_disposeTranslationUnit)> unit(
      raw, Clang().clang_disposeTranslationUnit);
  if (status != CXError_Success) throw Error(ErrorCode::InvalidArgument, "Clang could not open " + path);
  const auto cursor = Clang().clang_getTranslationUnitCursor(unit.get());
  HeaderInterfaces interfaces;
  FindInterfaces(cursor, interfaces);
  // Auxiliary headers can include bindings that this scan will generate.
  if (!interfaces.definitions.empty() || interfaces.uses_marker) CheckDiagnostics(unit.get(), path);
  if (interfaces.definitions.empty()) return;

  WireDefinitions definitions;
  FindWireDefinitions(cursor, definitions);
  std::set<std::string> receivers;
  std::ostringstream body;
  bool has_views = false;
  bool has_subscriptions = false;
  auto contracts = Json::array();
  for (const auto interface : interfaces.definitions) {
    const Schema schema(interface, definitions);
    has_views = has_views || std::ranges::any_of(schema.operations, &Operation::ReturnsView);
    has_subscriptions = has_subscriptions || std::ranges::any_of(schema.operations, &Operation::ReturnsSubscription);
    const auto [id, version] = ContractIdentity(interface, schema.interface_name);
    auto manifest = schema.Describe(id, version);
    // Hash the wire schema before adding its publication metadata.
    const auto fingerprint = Sha256(AsBytes(manifest.dump()));
    manifest["fingerprint"] = fingerprint;
    manifest["interface"] = schema.interface_name;
    for (const auto& operation : schema.operations) {
      for (const auto& parameter : operation.parameters) {
        if (parameter.receiver_source.empty()) continue;
        const auto receiver = headers.find(fs::canonical(parameter.receiver_source));
        if (receiver == headers.end()) {
          Reject(interface, "Add callback contract header " + PathText(parameter.receiver_source) + " to HEADERS");
        }
        // Resolve the include between the two published headers.
        auto binding = receiver->second;
        binding.replace_extension(".bindings.h");
        const auto include = binding.lexically_relative(relative.parent_path()).generic_u8string();
        receivers.emplace(include.begin(), include.end());
      }
    }
    EmitBinding(body, schema, id, version, fingerprint);
    contracts.push_back(std::move(manifest));
  }

  std::ostringstream bindings;
  bindings << "#pragma once\n\n"
           << "/// @file\n/// @brief Generated bindings shared by the host and the plugin.\n"
           << "///\n/// Include this header in plugin code that implements or calls the published interfaces.\n\n"
           << "#include \"" << PathText(relative.filename()) << "\"\n#include <huxerui/pluginkit/detail/extension.h>\n";
  if (has_views) bindings << "#include <huxerui/pluginkit/detail/remote_view.h>\n";
  if (has_subscriptions) bindings << "#include <huxerui/pluginkit/detail/subscription.h>\n";
  for (const auto& receiver : receivers) bindings << "#include \"" << receiver << "\"\n";
  bindings << body.view();

  auto artifact = relative;
  artifact.replace_extension(".bindings.h");
  const auto bindings_name = PathText(artifact.filename());
  AddSdkFile(files, artifact, header, std::move(bindings).str());
  artifact = relative;
  AddSdkFile(files, artifact.replace_extension(".host.h"), header, EmitHost(bindings_name));
  artifact = relative;
  AddSdkFile(files, artifact.replace_extension(".contract.json"), header, contracts.dump(2));
}

void Generate(const fs::path& base, const fs::path& output, const fs::path& list, std::span<const fs::path> options) {
  if (base == output) throw Error(ErrorCode::InvalidArgument, "The SDK output directory must differ from the header base");
  const auto headers = ReadSdkHeaders(base, list);
  const auto arguments = CompilerArguments(base, options);
  std::vector<const char*> argv;
  for (const auto& argument : arguments) argv.push_back(argument.c_str());
  std::unique_ptr<void, decltype(&::clang_disposeIndex)> index(Clang().clang_createIndex(0, 0), Clang().clang_disposeIndex);

  SdkFiles files;
  for (const auto& [source, relative] : headers) {
    GenerateHeader(index.get(), source, relative, headers, argv, files);
  }
  for (const auto& [relative, file] : files) {
    for (auto parent = relative.parent_path(); !parent.empty(); parent = parent.parent_path()) {
      const auto existing = files.find(parent);
      if (existing != files.end()) RejectSdkPath(parent, existing->second.source, file.source);
    }
  }
  fs::create_directories(output);
  std::string inventory;
  for (const auto& [relative, file] : files) {
    const auto path = output / relative;
    fs::create_directories(path.parent_path());
    WriteAtomicFile(path, AsBytes(file.contents));
    const auto name = relative.generic_u8string();
    inventory.append(name.begin(), name.end());
    inventory.push_back('\n');
  }
  // Publish the file list only after all headers and bindings are ready.
  WriteAtomicFile(output / ".hpk-sdk-files", AsBytes(inventory));
}

} // namespace

void huxerui::pluginkit::detail::GenerateAbi(std::span<const fs::path> options) {
  if (options.size() < 2 || options[1] != "--") throw Error(ErrorCode::InvalidArgument, "Use hpk abi <output> -- <target compiler options>");
  const auto arguments = CompilerArguments(fs::current_path(), options.subspan(2));
  std::vector<const char*> argv;
  for (const auto& value : arguments) argv.push_back(value.c_str());
  const char source[] = "#include <huxerui/pluginkit/plugin.h>\n";
  CXUnsavedFile input{"hpk-target-abi.cpp", source, sizeof(source) - 1};
  auto index = Clang().clang_createIndex(0, 0);
  CXTranslationUnit unit = nullptr;
  const auto status = Clang().clang_parseTranslationUnit2FullArgv(index, input.Filename, argv.data(),
      static_cast<int>(argv.size()), &input, 1, CXTranslationUnit_SkipFunctionBodies, &unit);
  const auto dispose = [&] { if (unit) Clang().clang_disposeTranslationUnit(unit); Clang().clang_disposeIndex(index); };
  try {
    if (status != CXError_Success) throw Error(ErrorCode::InvalidArgument, "Cannot parse target ABI");
    CheckDiagnostics(unit, input.Filename);
    std::string abi;
    Clang().clang_visitChildren(Clang().clang_getTranslationUnitCursor(unit), [](CXCursor cursor, CXCursor, CXClientData data) {
      if (Clang().clang_getCursorKind(cursor) == CXCursor_VarDecl && Text(Clang().clang_getCursorSpelling(cursor)) == "CppAbi") {
        if (auto value = Clang().clang_Cursor_Evaluate(cursor)) {
          if (Clang().clang_EvalResult_getKind(value) == CXEval_StrLiteral) *static_cast<std::string*>(data) = Clang().clang_EvalResult_getAsStr(value);
          Clang().clang_EvalResult_dispose(value);
        }
      }
      return CXChildVisit_Recurse;
    }, &abi);
    if (abi.empty()) throw Error(ErrorCode::InvalidArgument, "Cannot evaluate target C++ ABI");
    WriteAtomicFile(options[0], AsBytes(abi));
  } catch (...) { dispose(); throw; }
  dispose();
}

void huxerui::pluginkit::detail::GenerateSdk(std::span<const fs::path> args) {
  if (args.size() < 3 || (args.size() > 3 && args[3] != "--")) {
    throw Error(ErrorCode::InvalidArgument,
                "Usage: hpk gen <base-directory> <output-dir> <header-list> [-- <clang-options>]");
  }
  const auto base = fs::canonical(fs::absolute(args[0]));
  const auto output = fs::weakly_canonical(fs::absolute(args[1]));
  Generate(base, output, args[2], args.subspan(std::min<std::size_t>(4, args.size())));
}

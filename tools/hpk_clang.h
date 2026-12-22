#pragma once

#include <clang-c/Index.h>

#include <filesystem>

namespace huxerui::pluginkit::detail {

#define HPK_CLANG_SYMBOLS(X) \
  X(clang_CXXMethod_isConst) \
  X(clang_CXXMethod_isPureVirtual) \
  X(clang_CXXMethod_isStatic) \
  X(clang_CXXMethod_isVirtual) \
  X(clang_CXXRecord_isAbstract) \
  X(clang_EnumDecl_isScoped) \
  X(clang_Cursor_Evaluate) \
  X(clang_Cursor_getArgument) \
  X(clang_Cursor_getNumArguments) \
  X(clang_Cursor_getNumTemplateArguments) \
  X(clang_Cursor_getTemplateArgumentKind) \
  X(clang_Cursor_getTemplateArgumentUnsignedValue) \
  X(clang_Cursor_isBitField) \
  X(clang_Cursor_isInlineNamespace) \
  X(clang_Cursor_isNull) \
  X(clang_Cursor_isVariadic) \
  X(clang_EvalResult_dispose) \
  X(clang_EvalResult_getAsStr) \
  X(clang_EvalResult_getKind) \
  X(clang_File_isEqual) \
  X(clang_Location_isFromMainFile) \
  X(clang_Location_isInSystemHeader) \
  X(clang_Type_getCXXRefQualifier) \
  X(clang_Type_getNumTemplateArguments) \
  X(clang_Type_getTemplateArgumentAsType) \
  X(clang_createIndex) \
  X(clang_defaultDiagnosticDisplayOptions) \
  X(clang_disposeDiagnostic) \
  X(clang_disposeIndex) \
  X(clang_disposeString) \
  X(clang_disposeTranslationUnit) \
  X(clang_equalTypes) \
  X(clang_formatDiagnostic) \
  X(clang_getCString) \
  X(clang_getCXXAccessSpecifier) \
  X(clang_getCanonicalType) \
  X(clang_getCursorExceptionSpecificationType) \
  X(clang_getCursorKind) \
  X(clang_getCursorLocation) \
  X(clang_getCursorResultType) \
  X(clang_getCursorSemanticParent) \
  X(clang_getCursorSpelling) \
  X(clang_getCursorType) \
  X(clang_getDiagnostic) \
  X(clang_getDiagnosticSeverity) \
  X(clang_getEnumConstantDeclUnsignedValue) \
  X(clang_getEnumConstantDeclValue) \
  X(clang_getEnumDeclIntegerType) \
  X(clang_getFileName) \
  X(clang_getNumDiagnostics) \
  X(clang_getPointeeType) \
  X(clang_getSpecializedCursorTemplate) \
  X(clang_getSpellingLocation) \
  X(clang_getTranslationUnitCursor) \
  X(clang_getTypeDeclaration) \
  X(clang_getTypeSpelling) \
  X(clang_getTypedefDeclUnderlyingType) \
  X(clang_getUnqualifiedType) \
  X(clang_isAttribute) \
  X(clang_isConstQualifiedType) \
  X(clang_isCursorDefinition) \
  X(clang_isVolatileQualifiedType) \
  X(clang_parseTranslationUnit2FullArgv) \
  X(clang_visitChildren) \
  X(clang_getClangVersion)

// Resolve libclang only for commands that parse SDK headers.
class ClangApi {
public:
  ClangApi();
  ~ClangApi();
  ClangApi(const ClangApi&) = delete;
  ClangApi& operator=(const ClangApi&) = delete;

  std::filesystem::path executable;
  std::filesystem::path resource_directory;

#define HPK_DECLARE_CLANG_SYMBOL(name) decltype(&::name) name = nullptr;
  HPK_CLANG_SYMBOLS(HPK_DECLARE_CLANG_SYMBOL)
#undef HPK_DECLARE_CLANG_SYMBOL

private:
  void* library_ = nullptr;
};

const ClangApi& Clang();
#if defined(__APPLE__)
std::filesystem::path AppleSdk();
#endif

} // namespace huxerui::pluginkit::detail

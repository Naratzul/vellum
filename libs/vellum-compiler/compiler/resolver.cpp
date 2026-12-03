#include "resolver.h"

#include "analyze/import_library.h"
#include "common/types.h"
#include "compiler/builtin_functions.h"
#include "compiler/local_var_mangling.h"
#include "compiler_error_handler.h"
#include "lexer/token.h"
#include "vellum/vellum_function.h"
#include "vellum/vellum_identifier.h"
#include "vellum/vellum_property.h"
#include "vellum/vellum_type.h"

namespace vellum {
using common::Opt;
using common::Set;
using common::Vec;

void Resolver::startFunction(const VellumFunction& func) {
  currentFunction = func;
  pushScope();
  for (const auto& param : func.getParameters()) {
    pushLocalVar(param, param.getNameLocation());
  }
}

void Resolver::endFunction() {
  assert(currentFunction.has_value());
  popScope();
  currentFunction = std::nullopt;
}

void Resolver::pushScope() { scopes.emplace_back(); }
void Resolver::popScope() { scopes.pop_back(); }

namespace {
bool isDeclaredInOuterScopes(const Vec<Scope>& scopes,
                             VellumIdentifier name) {
  if (scopes.size() <= 1) {
    return false;
  }
  for (auto it = scopes.rbegin() + 1; it != scopes.rend(); ++it) {
    if (it->getVariable(name)) {
      return true;
    }
  }
  return false;
}

}  // namespace

void Resolver::pushLocalVar(const VellumVariable& var, Token location) {
  auto& scope = scopes.back();
  if (scope.contains(var.getName())) {
    errorHandler->errorAt(
        location, "Variable with name '{}' already defined in this scope.",
        var.getName().toString());
    return;
  }
  for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
    if (auto existing = it->findCaseInsensitive(var.getName())) {
      if (existing->getName() != var.getName()) {
        errorHandler->errorAt(
            location, CompilerErrorKind::CaseConflict,
            "Variable '{}' conflicts with '{}'. When compiled to PEX (Papyrus "
            "format), these names are case-insensitive and would create a "
            "duplicate.",
            var.getName().toString(), existing->getName().toString());
        return;
      }
    }
  }
  VellumVariable varToPush = var;
  if (!varToPush.getPexName() &&
      isDeclaredInOuterScopes(scopes, var.getName())) {
    varToPush.setPexName(mangleLocalPexName(var.getName().getValue(), scopes.size()));
  }
  scopes.back().pushVar(varToPush);
}

void Resolver::popLocalVar() { scopes.back().popVar(); }
void Resolver::popLocalVar(int count) { scopes.back().popVar(count); }

Opt<VellumVariable> Resolver::getLocalVarInCurrentScope(
    VellumIdentifier name) const {
  return scopes.back().getVariable(name);
}

Opt<VellumValue> Resolver::resolveIdentifier(
    VellumIdentifier identifier) const {
  if (auto var = findLocalVariable(identifier)) {
    return var;
  }

  if (auto id = object.findIdentifier(identifier)) {
    return id;
  }

  if (auto func = builtinFunctions->getFunction(identifier)) {
    return *func;
  }

  if (auto func = resolveParentFunction(identifier)) {
    return *func;
  }

  if (auto prop = resolveParentProperty(identifier)) {
    return prop;
  }

  return resolveScriptType(identifier);
}

bool Resolver::isInstanceMember(VellumIdentifier identifier) const {
  if (findLocalVariable(identifier)) return false;

  if (auto id = object.findIdentifier(identifier)) {
    switch (id->getType()) {
      case VellumValueType::Variable:
      case VellumValueType::Property:
        return true;
      case VellumValueType::Function:
        return !id->asFunction().isStatic();
      default:
        return false;
    }
  }

  return false;
}

Opt<VellumValue> Resolver::resolveProperty(VellumType type,
                                           VellumIdentifier member) const {
  if (type.isArray()) {
    if (member.toString() == "length") {
      VellumProperty lengthProp(VellumIdentifier("length"),
                                VellumType::literal(VellumLiteralType::Int),
                                true);
      lengthProp.setIntrinsicKind(IntrinsicKind::ArrayLength);
      return VellumValue(lengthProp);
    }
    return std::nullopt;
  }

  if (isObjectScriptType(type)) {
    if (auto prop = object.findProperty(member)) {
      return prop;
    }
    return resolveParentProperty(member);
  }

  if (type.getState() == VellumTypeState::Identifier) {
    if (const Resolver* resolver = moduleResolver(type.asIdentifier())) {
      return resolver->resolveProperty(type, member);
    }
  }

  return std::nullopt;
}

Opt<VellumFunction> Resolver::resolveFunction(VellumType type,
                                              VellumIdentifier function) const {
  if (type.isArray()) {
    const auto funcName = std::string(function.toString());
    if (funcName == "find" || funcName == "rfind") {
      const auto elementType = type.asArraySubtype();
      assert(elementType);

      Vec<VellumVariable> parameters;
      parameters.emplace_back(VellumIdentifier("value"), *elementType);
      parameters.emplace_back(VellumIdentifier("startIndex"),
                              VellumType::literal(VellumLiteralType::Int));

      VellumFunction arrayFunc(function,
                               VellumType::literal(VellumLiteralType::Int),
                               parameters, false);
      arrayFunc.setIntrinsicKind(funcName == "find"
                                     ? IntrinsicKind::ArrayFind
                                     : IntrinsicKind::ArrayRFind);
      return arrayFunc;
    }
    return std::nullopt;
  }

  if (isObjectScriptType(type)) {
    if (auto func = object.findFunction(function)) {
      return func;
    }

    // Papyrus treats identifiers as case-insensitive; Vellum modules stay exact.
    if (isPapyrusModule(object.getType().asIdentifier())) {
      if (auto func = object.findFunctionCaseInsensitive(function)) {
        return func;
      }
    }

    if (auto func = builtinFunctions->getFunction(function)) {
      return func;
    }

    return resolveParentFunction(function);
  }

  if (type.getState() == VellumTypeState::Identifier) {
    return resolveModuleFunction(type, function);
  }

  return std::nullopt;
}

Opt<VellumFunction> Resolver::getEmptyStateFunction(
    VellumIdentifier id) const {
  if (auto func = getFunction(id)) {
    return func;
  }
  return resolveParentFunction(id);
}

Opt<VellumFunction> Resolver::resolveParentFunction(
    VellumIdentifier function) const {
  if (auto type = parentIdentifier()) {
    return resolveModuleFunction(*type, function);
  }
  return std::nullopt;
}

Vec<ImportedFunction> Resolver::resolveImportedFunction(
    VellumIdentifier function) const {
  Vec<ImportedFunction> result;

  for (const auto& importName : importedObjects) {
    const Resolver* resolver = moduleResolver(importName);
    if (!resolver) continue;

    auto type = resolver->getObjectType();
    if (auto func = resolver->resolveFunction(type, function)) {
      if (func->isStatic()) {
        result.emplace_back(type, *func);
      }
    }
  }

  return result;
}

Opt<VellumValue> Resolver::resolveParentProperty(
    VellumIdentifier member) const {
  if (auto type = parentIdentifier()) {
    if (const Resolver* parentResolver = moduleResolver(type->asIdentifier())) {
      return parentResolver->resolveProperty(*type, member);
    }
  }
  return std::nullopt;
}

Opt<VellumVariable> Resolver::resolveVariable(VellumType type,
                                              VellumIdentifier name) const {
  if (auto var = findLocalVariable(name)) {
    return var;
  }

  if (type == object.getType()) {
    return object.findVariable(name);
  }

  if (type.getState() == VellumTypeState::Identifier) {
    if (const Resolver* resolver = moduleResolver(type.asIdentifier())) {
      return resolver->getObject().findVariable(name);
    }
  }

  return std::nullopt;
}

Opt<VellumType> Resolver::resolveScriptType(VellumIdentifier identifier) const {
  auto type = VellumType::identifier(identifier);

  if (object.getType() == type) {
    return object.getType();
  }

  for (const auto& importedObject : importedObjects) {
    auto importType = VellumType::identifier(importedObject);
    // Check if it's an exact match (case-sensitive)
    if (importType == type) {
      return importType;
    }
    // For Papyrus modules, also check case-insensitive match
    if (auto module = importLibrary->findModule(importedObject)) {
      if (module->getType() == ImportModuleType::Papyrus) {
        if (equalsCaseInsensitive(importedObject, identifier)) {
          return importType;
        }
      }
    }
  }

  if (importLibrary->findModule(identifier)) {
    return type;
  }

  return std::nullopt;
}

VellumType Resolver::resolveType(VellumType unresolvedType,
                                 Token location) const {
  if (unresolvedType.isResolved()) {
    return unresolvedType;
  }

  if (unresolvedType.isArray()) {
    return VellumType::array(
        resolveType(*unresolvedType.asArraySubtype(), location));
  }

  const std::string_view rawType = unresolvedType.asRawType();
  assert(!rawType.empty());

  VellumType type = VellumType::unresolved("");
  if (literalTypeFromString(unresolvedType.asRawType()).has_value()) {
    type = VellumType::literal(resolveValueType(unresolvedType.asRawType()));
  } else {
    type = resolveObjectType(unresolvedType.asRawType(), location);
  }

  return type;
}

VellumLiteralType Resolver::resolveValueType(std::string_view rawType) const {
  return literalTypeFromString(rawType).value();
}

VellumType Resolver::resolveObjectType(std::string_view rawType,
                                       Token location) const {
  VellumIdentifier identifier(rawType);
  if (auto type = resolveScriptType(identifier)) {
    return type.value();
  }

  errorHandler->errorAt(location, "Undefined type '{}'.", rawType);

  return VellumType::unresolved(rawType);
}

const Resolver* Resolver::findScriptResolver(
    VellumIdentifier scriptName) const {
  if (object.getType().getState() == VellumTypeState::Identifier) {
    if (object.getType().asIdentifier() == scriptName) {
      return this;
    }
  }

  for (const auto& importedObject : importedObjects) {
    auto module = importLibrary->findModule(importedObject);
    if (!module) continue;
    const bool matches =
        importedObject == scriptName ||
        (module->getType() == ImportModuleType::Papyrus &&
         equalsCaseInsensitive(importedObject, scriptName));
    if (!matches) continue;
    if (auto res = module->getResolver()) {
      return res.get();
    }
  }

  return moduleResolver(scriptName);
}

bool Resolver::isScriptSubtypeOf(VellumIdentifier derived,
                                 VellumIdentifier base) const {
  if (derived == base) {
    return true;
  }

  Set<VellumIdentifier> visited;
  VellumIdentifier cur = derived;
  for (int depth = 0; depth < 64; ++depth) {
    if (visited.count(cur)) {
      return false;
    }
    visited.insert(cur);

    const Resolver* r = findScriptResolver(cur);
    if (!r) {
      return false;
    }
    Opt<VellumType> p = r->getParentType();
    if (!p || p->getState() != VellumTypeState::Identifier) {
      return false;
    }
    cur = p->asIdentifier();
    if (cur == base) {
      return true;
    }
  }
  return false;
}

Opt<VellumFunction> Resolver::resolveModuleFunction(
    VellumType type, VellumIdentifier function) const {
  const Resolver* resolver = moduleResolver(type.asIdentifier());
  if (!resolver) {
    return std::nullopt;
  }
  return resolver->resolveFunction(type, function);
}

const Resolver* Resolver::moduleResolver(VellumIdentifier name) const {
  auto module = importLibrary->findModule(name);
  return module ? module->getResolver().get() : nullptr;
}

bool Resolver::isPapyrusModule(VellumIdentifier name) const {
  auto module = importLibrary->findModule(name);
  return module && module->getType() == ImportModuleType::Papyrus;
}

bool Resolver::isObjectScriptType(VellumType type) const {
  const VellumType objectType = object.getType();
  if (type == objectType) {
    return true;
  }
  if (type.getState() != VellumTypeState::Identifier ||
      objectType.getState() != VellumTypeState::Identifier) {
    return false;
  }
  const VellumIdentifier objectId = objectType.asIdentifier();
  return isPapyrusModule(objectId) &&
         equalsCaseInsensitive(type.asIdentifier(), objectId);
}

Opt<VellumVariable> Resolver::findLocalVariable(VellumIdentifier name) const {
  for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
    if (auto var = it->getVariable(name)) {
      return var;
    }
  }
  return std::nullopt;
}

Opt<VellumType> Resolver::parentIdentifier() const {
  if (!parentType || parentType->getState() != VellumTypeState::Identifier) {
    return std::nullopt;
  }
  return parentType;
}
}  // namespace vellum
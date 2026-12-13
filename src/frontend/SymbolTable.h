// Symbols and scopes.
//
// Variables (and constants) and functions live in separate namespaces: a
// local variable may share its name with a function.  At the top level,
// however, a name may be used only once.

#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "frontend/SysYTypes.h"

namespace ir {
struct Value;
struct Function;
} // namespace ir

namespace sysy {

struct Symbol {
  std::string name;
  Type *type = nullptr;
  bool isConst = false;
  bool isParam = false;
  bool isGlobal = false;
  int line = 0;

  // Compile-time values of a const declaration.
  bool hasValue = false; // const scalar: `value` is valid
  int32_t value = 0;
  std::vector<int32_t> elems; // const array: elements in row-major order

  // Storage (an alloca or a global), filled in by IR generation.  Const
  // scalars have none because every use is folded to a constant.
  ir::Value *ptr = nullptr;
};

struct FunctionSymbol {
  std::string name;
  Type *type = nullptr; // TypeKind::Function
  bool isBuiltin = false;
  int line = 0;
  std::vector<Symbol *> params;
  ir::Function *func = nullptr; // filled in by IR generation
};

class Scope {
public:
  explicit Scope(Scope *parent) : parent_(parent) {}

  Scope *parent() const { return parent_; }

  // Returns false when the name is already taken in this scope.
  bool declare(const std::string &name, Symbol *symbol) {
    return symbols_.emplace(name, symbol).second;
  }

  // Looks the name up in this scope only.
  Symbol *lookupLocal(const std::string &name) {
    auto it = symbols_.find(name);
    return it == symbols_.end() ? nullptr : it->second;
  }

private:
  Scope *parent_;
  std::unordered_map<std::string, Symbol *> symbols_;
};

// Owns every symbol and tracks the current scope.
class SymbolTable {
public:
  SymbolTable();

  Scope *globalScope() { return scopes_.front().get(); }
  Scope *currentScope() { return current_; }
  void pushScope();
  void popScope();

  // Walks the scope chain from the inside out.
  Symbol *lookupVariable(const std::string &name);
  FunctionSymbol *lookupFunction(const std::string &name);

  // Creates a symbol in the current scope.  The second element is false when
  // the name is already taken there; the first is the existing symbol then.
  std::pair<Symbol *, bool> declareVariable(const std::string &name, Type *type,
                                            bool isConst, int line);
  // Functions always go into the global scope.  The second element is false
  // when another function already has the name.
  std::pair<FunctionSymbol *, bool> declareFunction(const std::string &name,
                                                    Type *type, bool isBuiltin,
                                                    int line);
  // The global variable that clashes with a function name, if any.
  Symbol *globalVariable(const std::string &name);

private:
  std::vector<std::unique_ptr<Scope>> scopes_;
  Scope *current_ = nullptr;
  std::vector<std::unique_ptr<Symbol>> symbols_;
  std::vector<std::unique_ptr<FunctionSymbol>> functions_;
  std::unordered_map<std::string, FunctionSymbol *> functionMap_;
};

} // namespace sysy

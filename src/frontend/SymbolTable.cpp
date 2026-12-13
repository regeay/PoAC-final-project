#include "frontend/SymbolTable.h"

namespace sysy {

SymbolTable::SymbolTable() {
  scopes_.push_back(std::make_unique<Scope>(nullptr));
  current_ = scopes_.front().get();
}

void SymbolTable::pushScope() {
  scopes_.push_back(std::make_unique<Scope>(current_));
  current_ = scopes_.back().get();
}

void SymbolTable::popScope() {
  current_ = current_->parent();
  // The scope itself stays alive: symbols in it are referenced from the AST.
}

Symbol *SymbolTable::lookupVariable(const std::string &name) {
  for (Scope *scope = current_; scope; scope = scope->parent())
    if (Symbol *symbol = scope->lookupLocal(name))
      return symbol;
  return nullptr;
}

FunctionSymbol *SymbolTable::lookupFunction(const std::string &name) {
  auto it = functionMap_.find(name);
  return it == functionMap_.end() ? nullptr : it->second;
}

std::pair<Symbol *, bool> SymbolTable::declareVariable(const std::string &name,
                                                       Type *type, bool isConst,
                                                       int line) {
  if (Symbol *existing = current_->lookupLocal(name))
    return {existing, false};
  auto symbol = std::make_unique<Symbol>();
  symbol->name = name;
  symbol->type = type;
  symbol->isConst = isConst;
  symbol->isGlobal = current_ == globalScope();
  symbol->line = line;
  Symbol *ptr = symbol.get();
  symbols_.push_back(std::move(symbol));
  current_->declare(name, ptr);
  return {ptr, true};
}

std::pair<FunctionSymbol *, bool>
SymbolTable::declareFunction(const std::string &name, Type *type,
                             bool isBuiltin, int line) {
  auto it = functionMap_.find(name);
  if (it != functionMap_.end())
    return {it->second, false};
  auto symbol = std::make_unique<FunctionSymbol>();
  symbol->name = name;
  symbol->type = type;
  symbol->isBuiltin = isBuiltin;
  symbol->line = line;
  FunctionSymbol *ptr = symbol.get();
  functions_.push_back(std::move(symbol));
  functionMap_.emplace(name, ptr);
  return {ptr, true};
}

Symbol *SymbolTable::globalVariable(const std::string &name) {
  return globalScope()->lookupLocal(name);
}

} // namespace sysy

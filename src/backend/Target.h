// The module-level view of the target: the assembly symbols.

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ir/IR.h"

namespace backend {

struct Symbol {
  std::string name;      // as written in the assembly
  bool external = false; // defined outside the module
  bool function = false;
  bool used = false; // the code refers to it
};

struct TargetInfo {
  std::vector<Symbol> symbols;
  // Functions and global variables of the module.
  std::unordered_map<const ir::Value *, int32_t> symbolOf;

  int32_t memsetSymbol = -1; // helpers the module defines when needed
  int32_t memcpySymbol = -1;
  int32_t memmoveSymbol = -1;
  bool needMemset = false;
  bool needMemcpy = false;
  bool needMemmove = false;

  int32_t mainSymbol = -1; // the user's main, which bagel$entry calls

  int32_t symbol(const ir::Value *v) const { return symbolOf.at(v); }
};

// Names the functions and globals of the module and the symbols the back end
// adds: the entry point, the runtime helpers and the private stack.
void buildTargetInfo(const ir::Module &module, TargetInfo &target);

} // namespace backend

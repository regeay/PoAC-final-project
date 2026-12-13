#include "backend/Target.h"

#include <algorithm>
#include <set>

namespace backend {

namespace {

std::string lowered(std::string text) {
  for (char &c : text)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  return text;
}

uint32_t hashName(const std::string &text) {
  uint32_t hash = 2166136261u;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 16777619u;
  }
  return hash;
}

std::string hex8(uint32_t value) {
  std::string text;
  for (int shift = 28; shift >= 0; shift -= 4)
    text += "0123456789abcdef"[(value >> shift) & 15];
  return text;
}

class SymbolTable {
public:
  explicit SymbolTable(TargetInfo &target) : target_(target) {}

  int32_t add(const std::string &name, bool external, bool function) {
    const int32_t index = static_cast<int32_t>(target_.symbols.size());
    target_.symbols.push_back(Symbol{name, external, function});
    taken_.insert(lowered(name));
    return index;
  }

  // The assembly name of a function or global of the module.  MASM folds
  // the case of identifiers, so two names that differ in case only (Foo and
  // foo) must not come out the same; a digest of the original tells them
  // apart then.
  std::string mangled(const std::string &name) {
    std::string clean;
    for (unsigned char c : name)
      clean += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '_'
                   ? static_cast<char>(c)
                   : '_';
    std::string candidate = "_bagel$" + clean.substr(0, 150);
    if (clean.size() > 150 || taken_.count(lowered(candidate))) {
      const std::string base = candidate + "$" + hex8(hashName(name));
      candidate = base;
      for (unsigned round = 1; taken_.count(lowered(candidate)); ++round)
        candidate = base + std::to_string(round);
    }
    return candidate;
  }

private:
  TargetInfo &target_;
  std::set<std::string> taken_;
};

} // namespace

void buildTargetInfo(const ir::Module &module, TargetInfo &target) {
  SymbolTable table(target);

  // What the back end names itself.  bagel$entry is what the runtime calls;
  // the others are the procedures that do the memory operations of the IR
  // and the stack the program runs on.
  table.add("_bagel$entry", false, true);
  target.memsetSymbol = table.add("_bagel$memset", false, true);
  target.memcpySymbol = table.add("_bagel$memcpy", false, true);
  target.memmoveSymbol = table.add("_bagel$memmove", false, true);
  table.add("_bagel$stack", false, false);

  // A function or a variable from outside keeps its C name.
  auto nameOf = [&](const ir::Value &value) {
    return value.name.compare(0, 1, "\01") == 0 ? value.name.substr(1)
                                                : table.mangled(value.name);
  };
  auto external = [&](const std::string &name) {
    return name.compare(0, 1, "\01") == 0 ? name.substr(1) : "_" + name;
  };

  for (ir::Function *fn : module.functions) {
    if (fn->isDeclaration) {
      target.symbolOf[fn] = table.add(external(fn->name), true, true);
      continue;
    }
    const int32_t index = table.add(nameOf(*fn), false, true);
    target.symbolOf[fn] = index;
    if (fn->name == "main")
      target.mainSymbol = index;
  }
  for (ir::GlobalVariable *g : module.globals)
    target.symbolOf[g] = g->isDeclaration()
                             ? table.add(external(g->name), true, false)
                             : table.add(nameOf(*g), false, false);
}

} // namespace backend

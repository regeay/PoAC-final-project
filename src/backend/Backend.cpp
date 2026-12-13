// Back end: LLVM IR to 32-bit x86 MASM assembly.
//
// The back end is a separate stage that only sees IR.  Its input is the
// module that the front end produced, or the text of any .ll file with the
// same content; optimizeModule() rewrites the IR in place and emitMasm()
// lowers the result.
//
// The module is written for the common ground of ml.exe and llvm-ml: no
// OPTION or .stack directive, no read-only data section, and identifiers
// that stay apart when their case is folded.  bagel$entry, which the
// runtime calls, moves the program over to a stack of its own in the data
// segment, so that deep recursion and large arrays do not depend on the
// stack the linker gives the executable.

#include "backend/Backend.h"

#include <cstdio>
#include <string>
#include <vector>

#include "backend/Emit.h"
#include "backend/Target.h"

namespace backend {

namespace {

// The memory the program has for a stack: its lowest address, and its size.
const char *const StackSymbol = "_bagel$stack";
constexpr uint32_t StackBytes = 0x04000000; // 64 MiB

std::string hex(uint32_t value) {
  char text[16];
  std::snprintf(text, sizeof text, "0%Xh", value);
  return text;
}

// The directive that writes a global of this type, and its number of
// scalars; false for a type that is not an array of integers or pointers.
bool scalarInfo(const ir::Type *type, std::string &directive, uint64_t &count,
                unsigned &width) {
  const ir::Type *elem = type;
  while (elem->isArray())
    elem = elem->elem;
  if (elem->isPointer())
    width = 4;
  else if (elem->isInt() && elem->bits <= 32)
    width = (elem->bits + 7) / 8;
  else
    return false;
  directive = width == 4 ? "DD" : width == 2 ? "DW" : "DB";
  count = ir::typeSize(type) / width;
  return true;
}

// The text a scalar of an initializer is written as.
std::string scalarText(const ir::Value *v, unsigned width,
                       const TargetInfo &target) {
  if (v->vkind == ir::ValueKind::ConstantExpr) {
    const auto *expr = static_cast<const ir::ConstantExpr *>(v);
    std::string name = target.symbols[target.symbol(expr->global)].name;
    if (expr->offset) {
      name += expr->offset < 0 ? "-" : "+";
      name += hex(static_cast<uint32_t>(expr->offset < 0 ? -expr->offset
                                                         : expr->offset));
    }
    return name;
  }
  if (v->vkind == ir::ValueKind::Global || v->vkind == ir::ValueKind::Function)
    return target.symbols[target.symbol(v)].name;
  if (v->vkind == ir::ValueKind::ConstantInt) {
    const auto *c = static_cast<const ir::ConstantInt *>(v);
    // A dword is written signed, the narrower ones unsigned.
    const int64_t value =
        width == 4 ? c->sval() : static_cast<int64_t>(c->value);
    if (value < 0)
      return "-" + hex(static_cast<uint32_t>(-value));
    return hex(static_cast<uint32_t>(value));
  }
  return "0"; // null, undef, poison
}

// The scalars of an initializer in memory order, a null entry standing
// for a zero; false for anything that is not an array of integers or
// pointers.
bool flatten(const ir::Value *v, unsigned width,
             std::vector<const ir::Value *> &out) {
  switch (v->vkind) {
  case ir::ValueKind::ConstantArray:
    for (const ir::Constant *elem :
         static_cast<const ir::ConstantArray *>(v)->elems)
      if (!flatten(elem, width, out))
        return false;
    return true;
  case ir::ValueKind::ConstantZero:
    out.insert(out.end(), ir::typeSize(v->type) / width, nullptr);
    return true;
  case ir::ValueKind::ConstantNull:
  case ir::ValueKind::ConstantUndef:
  case ir::ValueKind::ConstantPoison:
    out.push_back(nullptr);
    return true;
  case ir::ValueKind::ConstantInt:
  case ir::ValueKind::ConstantExpr:
  case ir::ValueKind::Global:
  case ir::ValueKind::Function:
    out.push_back(v);
    return true;
  default:
    return false;
  }
}

// Appends the globals of the module: what is zero goes to `bss`, where it
// takes no room in the file, the rest to `data`.
bool emitGlobals(const ir::Module &module, const TargetInfo &target,
                 std::string &data, std::string &bss) {
  for (const ir::GlobalVariable *g : module.globals) {
    if (g->isDeclaration())
      continue;
    const std::string name = target.symbols[target.symbol(g)].name;
    std::string directive;
    uint64_t count = 0;
    unsigned width = 0;
    if (!scalarInfo(g->valueType, directive, count, width))
      return false;
    std::string line = width == 4 ? "ALIGN 4\n" : width == 2 ? "ALIGN 2\n" : "";

    std::vector<const ir::Value *> values;
    if (g->init->vkind != ir::ValueKind::ConstantZero &&
        !flatten(g->init, width, values))
      return false;
    bool zero = true;
    for (const ir::Value *v : values)
      if (v && (v->vkind != ir::ValueKind::ConstantInt ||
                static_cast<const ir::ConstantInt *>(v)->value != 0))
        zero = false;
    if (zero) {
      line += name + " " + directive + " " + hex(static_cast<uint32_t>(count)) +
              " DUP (?)";
      bss += line + "\n";
      continue;
    }
    std::string text;
    for (size_t i = 0; i < values.size(); ++i) {
      if (i % 12 == 0)
        text += i ? "\n  " + directive + " " : directive + " ";
      else
        text += ", ";
      text += values[i] ? scalarText(values[i], width, target) : "0";
    }
    data += line + name + " " + text + "\n";
  }
  return true;
}

// The memory operations of the IR as cdecl procedures with the ABI of the
// C library's: (destination, source, count), the result is the
// destination.  The direction flag is clear on entry, as the ABI says.
void appendHelpers(const TargetInfo &target, std::string &code) {
  if (target.needMemset) {
    code += R"(; void *memset(void *dst, int c, unsigned n)
_bagel$memset PROC
  push edi
  mov edi, DWORD PTR [esp+8]
  movzx eax, BYTE PTR [esp+12]
  imul eax, eax, 01010101h
  mov ecx, DWORD PTR [esp+16]
  mov edx, ecx
  shr ecx, 2
  and edx, 3
  rep stosd
  mov ecx, edx
  rep stosb
  mov eax, DWORD PTR [esp+8]
  pop edi
  ret
_bagel$memset ENDP

)";
  }
  if (target.needMemcpy || target.needMemmove) {
    code += R"(; void *memcpy(void *dst, const void *src, unsigned n)
_bagel$memcpy PROC
  push esi
  push edi
  mov edi, DWORD PTR [esp+12]
  mov esi, DWORD PTR [esp+16]
  mov ecx, DWORD PTR [esp+20]
  mov eax, edi
  mov edx, ecx
  shr ecx, 2
  and edx, 3
  rep movsd
  mov ecx, edx
  rep movsb
  pop edi
  pop esi
  ret
_bagel$memcpy ENDP

)";
  }
  if (target.needMemmove) {
    code += R"(; void *memmove(void *dst, const void *src, unsigned n)
_bagel$memmove PROC
  push esi
  push edi
  mov edi, DWORD PTR [esp+12]
  mov esi, DWORD PTR [esp+16]
  mov ecx, DWORD PTR [esp+20]
  mov eax, edi
  cmp edi, esi
  jb L$memmove_down
  ja L$memmove_up
  jmp L$memmove_done
L$memmove_down:
  mov edx, ecx
  shr ecx, 2
  and edx, 3
  rep movsd
  mov ecx, edx
  rep movsb
  jmp L$memmove_done
L$memmove_up:
  std
  lea edi, DWORD PTR [edi+ecx-1]
  lea esi, DWORD PTR [esi+ecx-1]
  rep movsb
  cld
L$memmove_done:
  pop edi
  pop esi
  ret
_bagel$memmove ENDP

)";
  }
}

} // namespace

bool emitMasm(ir::Module &module, std::string &out, std::string &error) {
  TargetInfo target;
  buildTargetInfo(module, target);

  // The functions first: they tell which of the outside symbols the module
  // refers to.
  std::string code = ".code\n\n";
  int nextLabel = 1;
  for (ir::Function *fn : module.functions) {
    if (fn->isDeclaration)
      continue;
    if (!emitFunction(module, *fn, target, code, nextLabel, error))
      return false;
  }
  if (target.mainSymbol >= 0) {
    // The runtime calls bagel$entry for the SysY function main.
    code += "; bagel$entry: what the runtime calls for main\n";
    code += "_bagel$entry PROC\n";
    code += "  push ebp\n";
    code += "  mov ebp, esp\n";
    code += "  mov esp, OFFSET " + std::string(StackSymbol) + " + " +
            hex(StackBytes) + "\n";
    code += "  call " + target.symbols[target.mainSymbol].name + "\n";
    code += "  mov esp, ebp\n";
    code += "  pop ebp\n";
    code += "  ret\n";
    code += "_bagel$entry ENDP\n\n";
  }
  appendHelpers(target, code);

  std::string text = ".686\n.model flat\n\n";
  for (const Symbol &symbol : target.symbols)
    if (symbol.external && symbol.used)
      text += "EXTERN " + symbol.name + (symbol.function ? ":PROC" : ":DWORD") +
              "\n";

  std::string data, bss;
  if (!emitGlobals(module, target, data, bss)) {
    error = "a global variable is not an array of integers or pointers";
    return false;
  }
  if (!data.empty())
    text += "\n.data\n" + data;
  // The stack the program runs on, its top a multiple of 16.
  text += "\n.data?\nALIGN 16\n" + std::string(StackSymbol) + " DB " +
          hex(StackBytes) + " DUP (?)\n";
  text += bss;

  out = std::move(text) + code + "END\n";
  return true;
}

} // namespace backend

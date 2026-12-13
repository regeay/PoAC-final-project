#include "backend/Machine.h"

#include <cstdio>
#include <string>

namespace backend {

const char *regName(Reg r) {
  static const char *const names[] = {"eax", "ecx", "edx", "ebx",
                                      "esp", "ebp", "esi", "edi"};
  return names[r & 7];
}

const char *byteRegName(Reg r) {
  static const char *const names[] = {"al", "cl", "dl", "bl"};
  return names[r & 3];
}

namespace {

const char *opName(MI::Op op) {
  switch (op) {
  case MI::Op::Copy:
    return "copy";
  case MI::Op::Lea:
    return "lea";
  case MI::Op::Load:
    return "load";
  case MI::Op::Store:
    return "store";
  case MI::Op::MovSx:
    return "movsx";
  case MI::Op::Add:
    return "add";
  case MI::Op::Sub:
    return "sub";
  case MI::Op::Mul:
    return "mul";
  case MI::Op::MulH:
    return "mulh";
  case MI::Op::And:
    return "and";
  case MI::Op::Or:
    return "or";
  case MI::Op::Xor:
    return "xor";
  case MI::Op::Shl:
    return "shl";
  case MI::Op::Shr:
    return "shr";
  case MI::Op::Sar:
    return "sar";
  case MI::Op::Div:
    return "sdiv";
  case MI::Op::DivU:
    return "udiv";
  case MI::Op::Rem:
    return "srem";
  case MI::Op::RemU:
    return "urem";
  case MI::Op::Neg:
    return "neg";
  case MI::Op::Not:
    return "not";
  case MI::Op::Setcc:
    return "setcc";
  case MI::Op::Cmov:
    return "cmov";
  case MI::Op::Jmp:
    return "jmp";
  case MI::Op::Jcc:
    return "jcc";
  case MI::Op::Call:
    return "call";
  case MI::Op::Ret:
    return "ret";
  case MI::Op::Trap:
    return "trap";
  }
  return "?";
}

std::string operandText(const MO &m, const std::vector<VRegInfo> *info) {
  auto number = [&](unsigned v) -> std::string {
    if (v < 8)
      return regName(static_cast<Reg>(v));
    if (info && (*info)[v].reg != NoReg)
      return "v" + std::to_string(v) + "(" + regName((*info)[v].reg) + ")";
    if (info)
      return "v" + std::to_string(v) + "([ebp" +
             std::to_string((*info)[v].slot) + "])";
    return "v" + std::to_string(v);
  };
  switch (m.kind) {
  case MO::Kind::None:
    return "-";
  case MO::Kind::VReg:
    return number(m.reg);
  case MO::Kind::Reg:
    return regName(static_cast<Reg>(m.reg));
  case MO::Kind::Imm:
    return std::to_string(m.imm);
  case MO::Kind::Sym:
    return "@sym" + std::to_string(m.symbol) + "+" + std::to_string(m.imm);
  case MO::Kind::Mem:
    return "[" + (m.base != NoReg ? number(m.base) : std::string()) +
           (m.index != NoReg
                ? "+" + number(m.index) + "*" + std::to_string(m.scale)
                : std::string()) +
           (m.imm ? (m.imm > 0 ? "+" : "") + std::to_string(m.imm)
                  : std::string()) +
           "]";
  }
  return "?";
}

} // namespace

void dumpMIR(const MFunction &fn, const std::vector<VRegInfo> *info) {
  for (size_t b = 0; b < fn.blocks.size(); ++b) {
    const MBlock &block = fn.blocks[b];
    std::string title =
        block.ir ? " ; " + block.ir->name : " ; made for copies";
    std::fprintf(stderr, "bb%zu%s\n", b, title.c_str());
    for (const MI &mi : block.insts) {
      std::fprintf(stderr, "  %4d %-6s %-14s", mi.pos, opName(mi.op),
                   mi.def.isNone() ? "" : operandText(mi.def, info).c_str());
      for (const MO &use : mi.uses)
        std::fprintf(stderr, " %s", operandText(use, info).c_str());
      if (mi.op == MI::Op::Jmp || mi.op == MI::Op::Jcc)
        std::fprintf(stderr, " -> bb%u", mi.target);
      if (mi.op == MI::Op::Call)
        std::fprintf(stderr, " sym%d", mi.symbol);
      std::fprintf(stderr, "\n");
    }
  }
}

} // namespace backend

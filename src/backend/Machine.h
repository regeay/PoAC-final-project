// Machine representation of one function for the 32-bit x86 back end.
//
// Instruction selection turns IR into instructions with virtual registers;
// the register allocator gives each virtual register a hard register or a
// stack slot; the emitter expands what is left of the x86 constraints (two
// operand instructions, fixed registers of shifts and divisions, at most
// one memory operand) and writes the MASM text.
//
// Pointers and integers live in 32-bit registers.  Values of i8 and i16 are
// kept zero-extended in them, as the loads that produce them are.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ir/IR.h"

namespace backend {

// Registers, in encoding order.  NoReg is also what says that an operand
// names no virtual register at all, so it lies beyond any number the counter
// of virtual registers can reach.
enum Reg : uint32_t {
  EAX = 0,
  ECX = 1,
  EDX = 2,
  EBX = 3,
  ESP = 4,
  EBP = 5,
  ESI = 6,
  EDI = 7,
  NoReg = 0xFFFFFFFFu
};

// The six registers the allocator hands out.
inline constexpr Reg AllocRegs[6] = {EAX, ECX, EDX, EBX, ESI, EDI};

inline uint8_t regBit(unsigned r) {
  return r > 7 ? 0 : static_cast<uint8_t>(1u << r);
}
// The registers that calls do not preserve.
inline constexpr uint8_t VolatileMask = (1u << EAX) | (1u << ECX) | (1u << EDX);

inline bool isVolatile(Reg r) {
  return r <= EDX;
}
inline bool hasLowByte(Reg r) {
  return r <= EBX;
}
const char *regName(Reg r);     // "eax"
const char *byteRegName(Reg r); // "al"

// One operand.
struct MO {
  enum class Kind : uint8_t { None, VReg, Reg, Imm, Sym, Mem };
  Kind kind = Kind::None;
  unsigned reg = NoReg;   // VReg: its number; Reg: the register
  int32_t imm = 0;        // Imm: the value; Sym and Mem: displacement
  int32_t symbol = -1;    // Sym and Mem: the module symbol the address holds
  unsigned base = NoReg;  // Mem: base register or virtual register
  unsigned index = NoReg; // Mem: index register or virtual register
  unsigned scale = 1;     // Mem: scale factor of the index
  unsigned width = 4;     // Mem: bytes touched

  static MO none() { return MO{}; }
  static MO vreg(unsigned number) {
    MO m;
    m.kind = Kind::VReg;
    m.reg = number;
    return m;
  }
  static MO preg(Reg r) {
    MO m;
    m.kind = Kind::Reg;
    m.reg = r;
    return m;
  }
  static MO ofImm(int32_t value) {
    MO m;
    m.kind = Kind::Imm;
    m.imm = value;
    return m;
  }
  // The address of a global, "OFFSET symbol + displacement".
  static MO sym(int32_t which, int32_t displacement = 0) {
    MO m;
    m.kind = Kind::Sym;
    m.symbol = which;
    m.imm = displacement;
    return m;
  }
  // A memory operand of `bytes` bytes.
  static MO mem(unsigned bytes = 4) {
    MO m;
    m.kind = Kind::Mem;
    m.width = bytes;
    return m;
  }
  // A global as a memory operand.
  static MO global(int32_t which, int32_t displacement, unsigned bytes = 4) {
    MO m = mem(bytes);
    m.symbol = which;
    m.imm = displacement;
    return m;
  }

  bool isNone() const { return kind == Kind::None; }
  bool isVReg() const { return kind == Kind::VReg; }
  bool isReg() const { return kind == Kind::Reg; }
  bool isImm() const { return kind == Kind::Imm; }
  bool isMem() const { return kind == Kind::Mem; }
  bool isSym() const { return kind == Kind::Sym; }
};

// One machine instruction.  The operands of each operation:
//
//   Copy, MovSx, Neg, Not   def = op(uses[0])
//   Lea, Load               def = [uses[0]]
//   Store                   [uses[1]] = uses[0]
//   Add ... Sar, MulH       def = uses[0] op uses[1]
//   Div, DivU, Rem, RemU    def = uses[0] / uses[1]   (EAX and EDX are used)
//   Setcc                   def = uses[0] <pred> uses[1]
//   Jcc                     jump to target if uses[0] <pred> uses[1]
//   Jmp                     jump to target
//   Cmov                    def = uses[0] <pred> 0 ? uses[2] : uses[3]
//   Call                    def = symbol(uses...) or, with symbol < 0,
//                           def = uses[0](uses[1]...)
//   Ret                     return uses[0] if there is one
//   Trap                    a trap, for code that cannot be reached
struct MI {
  enum class Op : uint8_t {
    Copy,
    Lea,
    Load,
    Store,
    MovSx,
    Add,
    Sub,
    Mul,
    MulH,
    And,
    Or,
    Xor,
    Shl,
    Shr,
    Sar,
    Div,
    DivU,
    Rem,
    RemU,
    Neg,
    Not,
    Setcc,
    Cmov,
    Jmp,
    Jcc,
    Call,
    Ret,
    Trap
  };

  Op op = Op::Copy;
  MO def; // Kind::None when the instruction has no result
  std::vector<MO> uses;
  ir::CmpPred pred = ir::CmpPred::EQ;
  unsigned target = 0; // Jmp and Jcc: the block
  int symbol = -1;     // Call: the callee; -1 for an indirect call
  unsigned width = 4;  // Load, Store and MovSx: bytes of the narrow operand

  // Constraints for the register allocator, as register bit masks.
  uint8_t lateClobber = 0;  // hold nothing that lives past the instruction
  uint8_t earlyClobber = 0; // the same from before the operands are read
  uint8_t defAvoid = 0;     // the result never gets these
  Reg defHint = NoReg;      // the result is best off in this one
  uint32_t readFirst = 0;   // operands read before the early clobber
  uint32_t coalesce = 0;    // operands whose register the result may take
                            // over when they die at this instruction

  int pos = 0;
  const ir::Instruction *origin = nullptr;
  // Set by the register allocator: the registers that hold something live
  // before and after the instruction.
  uint8_t liveIn = 0;
  uint8_t liveOut = 0;

  bool isTerminator() const {
    return op == Op::Jmp || op == Op::Jcc || op == Op::Ret || op == Op::Trap;
  }
  bool isCommutative() const {
    return op == Op::Add || op == Op::Mul || op == Op::And || op == Op::Or ||
           op == Op::Xor;
  }
};

struct MBlock {
  std::vector<MI> insts;
  std::vector<unsigned> preds;
  std::vector<unsigned> succs;
  const ir::Block *ir = nullptr; // the block this was built from, if any
};

// A stack slot reserved for one alloca.
struct FrameObject {
  const ir::Instruction *alloca = nullptr;
  int offset = 0;    // address relative to EBP, zero or negative
  uint32_t size = 0; // bytes, a multiple of 4
};

struct MFunction {
  std::vector<MBlock> blocks; // block 0 is the entry
  // Virtual registers.  Numbers 0 to 7 are the hard registers, so that a
  // memory operand can hold either kind in its base and index.
  unsigned numVRegs = 8;
  std::vector<FrameObject> frameObjects;
  int spillBytes = 0; // the spill slots, set by the register allocator

  unsigned newVReg() { return numVRegs++; }
};

// What the register allocator decided for one virtual register.
struct VRegInfo {
  int start = 0x7fffffff; // first position at which it is live
  int end = -1;           // last position at which it is used
  Reg reg = NoReg;        // NoReg when it is spilled or dead
  int slot = 0;           // spilled: the offset from EBP
};

// Adds the successors of the terminators of `block` to `out`.
void successors(const MBlock &block, std::vector<unsigned> &out);

// Writes the machine code of a function to standard error, for debugging;
// with `info`, after the registers were allocated.
void dumpMIR(const MFunction &fn, const std::vector<VRegInfo> *info);

} // namespace backend

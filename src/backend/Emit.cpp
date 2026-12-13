// Expansion of allocated machine instructions to x86 and the MASM text.
//
// What is left once every virtual register has a register or a stack slot:
//   - an x86 instruction reads its left operand and writes its result in
//     that same register, and takes at most one memory operand;
//   - divisions, shifts by a variable count and the byte results of
//     comparisons need particular registers;
//   - a memory operand cannot address through a register that was spilled.
// The expander adds the moves this takes, in scratch registers: ones that
// hold nothing live around the instruction, or else ones whose content it
// saves on the stack for the time of the instruction.

#include "backend/Emit.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "backend/ISel.h"

namespace backend {

namespace {

// The condition codes, in the order of ir::CmpPred.
const char *const conds[] = {"e",  "ne", "a",  "ae", "b",
                             "be", "g",  "ge", "l",  "le"};
constexpr uint8_t ByteRegs = 0x0f; // EAX to EBX have a low byte
using Op = MI::Op;

struct X86 {
  enum class Op : uint8_t {
    Mov,
    Movzx8,
    Movzx16,
    Movsx8,
    Movsx16,
    Lea,
    Add,
    Sub,
    And,
    Or,
    Xor,
    Imul2,
    Imul3,
    Imul1,
    Cmp,
    Test,
    Jmp,
    Jcc,
    Setcc,
    Cmov,
    Call,
    CallReg,
    Push,
    Pop,
    Ret,
    Neg,
    Not,
    Shl,
    Shr,
    Sar,
    Cdq,
    Idiv,
    Div,
    Int3
  };
  Op op = Op::Mov;
  MO dst, src, aux;    // aux: the immediate of Imul3
  unsigned target = 0; // Jmp and Jcc: the block
  ir::CmpPred pred = ir::CmpPred::EQ;
  int symbol = -1; // Call
};

// The stack frame of a function:
//
//   [EBP + 8]     first argument
//   [EBP]         the caller's EBP
//   [EBP - 4..]   the allocas and the spill slots, `bytes` in all
//   [.. - 4 * n]  the callee-saved registers, in the order of `saved`
//   [ESP]         ESP after the prologue; `reserved` bytes below EBP, so
//                 that ESP is a multiple of 16 when a call pushes its
//                 arguments
struct Frame {
  int bytes = 0;
  int reserved = 0;
  int savedAt = 0; // the offset of the first saved register, zero or negative
  Reg saved[3] = {EBX, ESI, EDI};
  unsigned savedCount = 0;

  // The offset of the i-th saved register.
  int slotOf(unsigned i) const {
    return savedAt - 4 * (static_cast<int>(i) + 1);
  }
};

MO frameSlot(int offset) {
  MO m = MO::mem();
  m.base = EBP;
  m.imm = offset;
  return m;
}

class Expander {
public:
  Expander(const MFunction &fn, const std::vector<VRegInfo> &info,
           std::vector<X86> &out, const Frame &frame)
      : fn_(fn), info_(info), out_(out), frame_(frame) {}

  bool failed() const { return failed_; }

  uint8_t scratchRegisters() const { return scratchRegisters_; }

  void prologue() {
    emit(X86::Op::Push, MO::preg(EBP));
    emit(X86::Op::Mov, MO::preg(EBP), MO::preg(ESP));
    if (frame_.reserved)
      emit(X86::Op::Sub, MO::preg(ESP), MO::ofImm(frame_.reserved));
    for (unsigned i = 0; i < frame_.savedCount; ++i)
      emit(X86::Op::Mov, frameSlot(frame_.slotOf(i)),
           MO::preg(frame_.saved[i]));
  }

  void expand(const MI &mi) {
    // The registers that hold what this instruction reads and writes.
    uint8_t operands = 0;
    auto note = [&](unsigned v) {
      if (v >= 8 && v < info_.size() && info_[v].reg != NoReg)
        operands = static_cast<uint8_t>(operands | regBit(info_[v].reg));
    };
    if (mi.def.isVReg())
      note(mi.def.reg);
    for (const MO &use : mi.uses) {
      if (use.isVReg())
        note(use.reg);
      else if (use.isMem()) {
        note(use.base);
        note(use.index);
      }
    }
    uint8_t all = 0;
    for (Reg r : AllocRegs)
      all = static_cast<uint8_t>(all | regBit(r));
    free_ = static_cast<uint8_t>(all & ~(mi.liveOut | operands));
    stealable_ = static_cast<uint8_t>(mi.liveOut & ~operands);
    stolen_.clear();

    switch (mi.op) {
    case Op::Copy: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      MO src = source(mi.uses[0]);
      if (def.isReg() || src.isImm())
        emit(X86::Op::Mov, def, src);
      else
        emit(X86::Op::Mov, def, MO::preg(toReg(src)));
      break;
    }
    case Op::Lea: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      const MO mem = memory(mi.uses[0]);
      if (mem.base == NoReg && mem.index == NoReg) {
        // The address is a constant: a displacement or the address of a
        // global.
        const MO address =
            mem.symbol >= 0 ? MO::sym(mem.symbol, mem.imm) : MO::ofImm(mem.imm);
        if (def.isReg() || address.isImm())
          emit(X86::Op::Mov, def, address);
        else
          emit(X86::Op::Mov, def, MO::preg(toReg(address)));
      } else if (def.isReg()) {
        emit(X86::Op::Lea, def, mem);
      } else {
        const Reg t = scratch();
        emit(X86::Op::Lea, MO::preg(t), mem);
        emit(X86::Op::Mov, def, MO::preg(t));
      }
      break;
    }
    case Op::Load: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      MO mem = memory(mi.uses[0]);
      mem.width = mi.width;
      // A load of fewer bytes brings a zero-extended value, as the IR does.
      const X86::Op op = mi.width == 1   ? X86::Op::Movzx8
                         : mi.width == 2 ? X86::Op::Movzx16
                                         : X86::Op::Mov;
      if (def.isReg()) {
        emit(op, def, mem);
      } else {
        const Reg t = scratch();
        emit(op, MO::preg(t), mem);
        emit(X86::Op::Mov, def, MO::preg(t));
      }
      break;
    }
    case Op::Store: {
      MO mem = memory(mi.uses[1]);
      mem.width = mi.width;
      MO src = source(mi.uses[0]);
      if (src.isMem())
        src = MO::preg(toReg(src));
      emit(X86::Op::Mov, mem, src);
      break;
    }
    case Op::MovSx: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      MO src = source(mi.uses[0]);
      if (src.isMem())
        src.width = mi.width;
      const X86::Op op = mi.width == 1 ? X86::Op::Movsx8 : X86::Op::Movsx16;
      if (def.isReg()) {
        emit(op, def, src);
      } else {
        const Reg t = scratch();
        emit(op, MO::preg(t), src);
        emit(X86::Op::Mov, def, MO::preg(t));
      }
      break;
    }
    case Op::Add:
      arithmetic(X86::Op::Add, true, result(mi.def), source(mi.uses[0]),
                 source(mi.uses[1]));
      break;
    case Op::Sub:
      arithmetic(X86::Op::Sub, false, result(mi.def), source(mi.uses[0]),
                 source(mi.uses[1]));
      break;
    case Op::And:
      arithmetic(X86::Op::And, true, result(mi.def), source(mi.uses[0]),
                 source(mi.uses[1]));
      break;
    case Op::Or:
      arithmetic(X86::Op::Or, true, result(mi.def), source(mi.uses[0]),
                 source(mi.uses[1]));
      break;
    case Op::Xor:
      arithmetic(X86::Op::Xor, true, result(mi.def), source(mi.uses[0]),
                 source(mi.uses[1]));
      break;
    case Op::Neg:
    case Op::Not:
      unary(mi.op == Op::Neg ? X86::Op::Neg : X86::Op::Not, mi.def,
            source(mi.uses[0]));
      break;
    case Op::Mul: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      MO a = source(mi.uses[0]);
      MO b = source(mi.uses[1]);
      if (a.isImm() && !b.isImm())
        std::swap(a, b);
      if (b.isImm()) {
        // imul reg, reg, imm has three real operands.
        if (def.isReg()) {
          if (a.isSym())
            a = MO::preg(toReg(a));
          X86 &x = emit(X86::Op::Imul3, def, a);
          x.aux = b;
        } else {
          if (a.isSym() || a.isImm())
            a = MO::preg(toReg(a));
          const Reg t = scratch();
          X86 &x = emit(X86::Op::Imul3, MO::preg(t), a);
          x.aux = b;
          emit(X86::Op::Mov, def, MO::preg(t));
        }
      } else {
        arithmetic(X86::Op::Imul2, true, def, a, b);
      }
      break;
    }
    case Op::MulH: {
      // EAX holds the left operand, the high half of the product comes out
      // in EDX: the one-operand form of imul is the signed full product.
      const uint8_t eaxEdx = static_cast<uint8_t>(regBit(EAX) | regBit(EDX));
      MO a = source(mi.uses[0]);
      if (!(a.isReg() && a.reg == EAX))
        emit(X86::Op::Mov, MO::preg(EAX), a);
      X86 &x =
          emit(X86::Op::Imul1, MO::none(), aside(source(mi.uses[1], eaxEdx)));
      (void)x;
      moveResult(mi.def, EDX);
      break;
    }
    case Op::Shl:
    case Op::Shr:
    case Op::Sar: {
      const X86::Op op = mi.op == Op::Shl   ? X86::Op::Shl
                         : mi.op == Op::Shr ? X86::Op::Shr
                                            : X86::Op::Sar;
      MO a = source(mi.uses[0]);
      MO b = source(mi.uses[1]);
      if (b.isImm()) {
        arithmetic(op, false, result(mi.def), a, b);
        break;
      }
      // The count is in ECX, which the allocator kept free here.
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      const Reg d =
          def.isReg() ? static_cast<Reg>(def.reg) : scratch(regBit(ECX));
      if (!(a.isReg() && a.reg == d))
        emit(X86::Op::Mov, MO::preg(d), a);
      if (!(b.isReg() && b.reg == ECX))
        emit(X86::Op::Mov, MO::preg(ECX), b);
      emit(op, MO::preg(d), MO::preg(ECX));
      if (!def.isReg())
        emit(X86::Op::Mov, def, MO::preg(d));
      break;
    }
    case Op::Div:
    case Op::DivU:
    case Op::Rem:
    case Op::RemU: {
      // EAX (and EDX) hold the dividend; the quotient comes out in EAX and
      // the remainder in EDX.
      const uint8_t eaxEdx = static_cast<uint8_t>(regBit(EAX) | regBit(EDX));
      MO a = source(mi.uses[0]);
      if (!(a.isReg() && a.reg == EAX))
        emit(X86::Op::Mov, MO::preg(EAX), a);
      const MO b = aside(source(mi.uses[1], eaxEdx));
      if (mi.op == Op::Div || mi.op == Op::Rem)
        emit(X86::Op::Cdq);
      else
        emit(X86::Op::Xor, MO::preg(EDX), MO::preg(EDX));
      emit(mi.op == Op::Div || mi.op == Op::Rem ? X86::Op::Idiv : X86::Op::Div,
           MO::none(), b);
      moveResult(mi.def, (mi.op == Op::Rem || mi.op == Op::RemU) ? EDX : EAX);
      break;
    }
    case Op::Setcc: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      const ir::CmpPred pred =
          compare(source(mi.uses[0]), source(mi.uses[1]), mi.pred);
      // setcc writes a byte; movzx makes the 0 or 1 a whole register.
      if (def.isReg() && hasLowByte(static_cast<Reg>(def.reg))) {
        X86 &x = emit(X86::Op::Setcc, def);
        x.pred = pred;
        emit(X86::Op::Movzx8, def, def);
      } else {
        const Reg s = scratch(ByteRegs);
        X86 &x = emit(X86::Op::Setcc, MO::preg(s));
        x.pred = pred;
        emit(X86::Op::Movzx8, MO::preg(s), MO::preg(s));
        emit(X86::Op::Mov, def, MO::preg(s));
      }
      break;
    }
    case Op::Jcc: {
      const ir::CmpPred pred =
          compare(source(mi.uses[0]), source(mi.uses[1]), mi.pred);
      // Both successors need the saved values and balanced stack. POP keeps
      // the comparison flags intact, so restore before taking either edge.
      restoreScratchRegisters();
      X86 &x = emit(X86::Op::Jcc);
      x.pred = pred;
      x.target = mi.target;
      break;
    }
    case Op::Jmp: {
      X86 &x = emit(X86::Op::Jmp);
      x.target = mi.target;
      break;
    }
    case Op::Cmov: {
      const MO def = result(mi.def);
      if (def.isNone())
        break;
      const ir::CmpPred pred =
          compare(source(mi.uses[0]), source(mi.uses[1]), mi.pred);
      MO yes = source(mi.uses[2]);
      MO no = source(mi.uses[3]);
      // mov leaves the flags alone; cmov reads them.
      if (def.isReg()) {
        emit(X86::Op::Mov, def, yes);
        if (no.isImm())
          no = MO::preg(toReg(no));
        X86 &x = emit(X86::Op::Cmov, def, no);
        x.pred = pred;
      } else {
        const Reg t = scratch();
        emit(X86::Op::Mov, MO::preg(t), yes);
        if (no.isImm())
          no = MO::preg(toReg(no));
        X86 &x = emit(X86::Op::Cmov, MO::preg(t), no);
        x.pred = pred;
        emit(X86::Op::Mov, def, MO::preg(t));
      }
      break;
    }
    case Op::Call: {
      const bool indirect = mi.symbol < 0;
      const unsigned first = indirect ? 1 : 0;
      const unsigned argc = static_cast<unsigned>(mi.uses.size()) - first;
      // A register for an indirect callee is found before anything goes on
      // the stack: a scratch register may be saved there itself.
      Reg callee = NoReg;
      if (indirect)
        callee = toReg(source(mi.uses[0]));
      // ESP is a multiple of 16 before the arguments are pushed.
      const unsigned pad = (16 - (4 * argc) % 16) % 16;
      if (pad)
        emit(X86::Op::Sub, MO::preg(ESP), MO::ofImm(static_cast<int32_t>(pad)));
      for (unsigned i = argc; i-- > 0;) {
        MO arg = source(mi.uses[first + i]);
        if (arg.isSym())
          arg = MO::preg(toReg(arg));
        emit(X86::Op::Push, arg);
      }
      if (indirect) {
        X86 &x = emit(X86::Op::CallReg, MO::preg(callee));
        (void)x;
      } else {
        X86 &x = emit(X86::Op::Call);
        x.symbol = mi.symbol;
      }
      const unsigned bytes = pad + 4 * argc;
      if (bytes)
        emit(X86::Op::Add, MO::preg(ESP),
             MO::ofImm(static_cast<int32_t>(bytes)));
      // The result is in EAX.
      const MO def = result(mi.def);
      if (!def.isNone() && !(def.isReg() && def.reg == EAX))
        emit(X86::Op::Mov, def, MO::preg(EAX));
      break;
    }
    case Op::Ret: {
      if (!mi.uses.empty()) {
        MO value = source(mi.uses[0]);
        if (!(value.isReg() && value.reg == EAX))
          emit(X86::Op::Mov, MO::preg(EAX), value);
      }
      epilogue();
      break;
    }
    case Op::Trap:
      emit(X86::Op::Int3);
      break;
    }
    // What was saved for the instruction comes back.
    restoreScratchRegisters();
  }

private:
  void restoreScratchRegisters() {
    for (auto it = stolen_.rbegin(); it != stolen_.rend(); ++it)
      emit(X86::Op::Pop, MO::preg(*it));
    stolen_.clear();
  }

  X86 &emit(X86::Op op, MO dst = MO::none(), MO src = MO::none()) {
    X86 x;
    x.op = op;
    x.dst = dst;
    x.src = src;
    out_.push_back(x);
    return out_.back();
  }

  void epilogue() {
    for (unsigned i = 0; i < frame_.savedCount; ++i)
      emit(X86::Op::Mov, MO::preg(frame_.saved[i]),
           frameSlot(frame_.slotOf(i)));
    emit(X86::Op::Mov, MO::preg(ESP), MO::preg(EBP));
    emit(X86::Op::Pop, MO::preg(EBP));
    emit(X86::Op::Ret);
  }

  // A register to use within one instruction: one that holds nothing, or
  // one whose content is saved on the stack for the time.  `exclude` names
  // registers the instruction needs for something else.
  Reg scratch(uint8_t exclude = 0) {
    const uint8_t candidates = static_cast<uint8_t>(free_ & ~exclude);
    for (Reg r : AllocRegs)
      if (candidates & regBit(r)) {
        free_ = static_cast<uint8_t>(free_ & ~regBit(r));
        scratchRegisters_ = static_cast<uint8_t>(scratchRegisters_ | regBit(r));
        return r;
      }
    const uint8_t victims = static_cast<uint8_t>(stealable_ & ~exclude);
    for (Reg r : AllocRegs)
      if (victims & regBit(r)) {
        emit(X86::Op::Push, MO::preg(r));
        stolen_.push_back(r);
        stealable_ = static_cast<uint8_t>(stealable_ & ~regBit(r));
        return r;
      }
    failed_ = true;
    return EAX;
  }

  // A read operand as the allocator placed it: a register or a stack slot.
  // What a memory operand addresses through is brought into hard registers
  // first, in scratch registers that keep clear of `exclude`.
  MO source(const MO &m, uint8_t exclude = 0) {
    if (!m.isVReg())
      return m.isMem() ? memory(m, exclude) : m;
    const VRegInfo &v = info_[m.reg];
    if (v.reg != NoReg)
      return MO::preg(v.reg);
    MO slot = MO::mem();
    slot.base = EBP;
    slot.imm = v.slot;
    return slot;
  }

  // Where the result goes: nowhere, a register or a stack slot.
  MO result(const MO &m) {
    if (!m.isVReg())
      return m;
    if (info_[m.reg].end < 0)
      return MO::none(); // never read
    return source(m);
  }

  // A memory operand whose base and index are hard registers.
  MO memory(const MO &m, uint8_t exclude = 0) {
    MO r = m;
    auto harden = [&](unsigned v) -> unsigned {
      if (v < 8)
        return v;
      const VRegInfo &vi = info_[v];
      if (vi.reg != NoReg)
        return vi.reg;
      const Reg s = scratch(exclude);
      MO slot = MO::mem();
      slot.base = EBP;
      slot.imm = vi.slot;
      emit(X86::Op::Mov, MO::preg(s), slot);
      return s;
    };
    if (r.base != NoReg)
      r.base = harden(r.base);
    if (r.index != NoReg)
      r.index = harden(r.index);
    return r;
  }

  // The right operand of a multiplication or division when it is not a
  // register or a memory operand: in a register that keeps clear of EAX and
  // EDX, which the instruction uses.
  MO aside(const MO &m) {
    if (m.isReg() || m.isMem())
      return m;
    const Reg t = scratch(static_cast<uint8_t>(regBit(EAX) | regBit(EDX)));
    emit(X86::Op::Mov, MO::preg(t), m);
    return MO::preg(t);
  }

  // A read operand that has to be in a register.
  Reg toReg(const MO &m) {
    if (m.isReg())
      return static_cast<Reg>(m.reg);
    const Reg s = scratch();
    emit(X86::Op::Mov, MO::preg(s), m);
    return s;
  }

  // dst = a op b for an instruction that reads and writes its left operand.
  void arithmetic(X86::Op op, bool commutative, const MO &def, MO a, MO b) {
    if (def.isNone())
      return;
    if (a.isSym())
      a = MO::preg(toReg(a));
    if (b.isSym())
      b = MO::preg(toReg(b));
    if (a.isImm() && !b.isImm()) {
      if (commutative)
        std::swap(a, b);
      else
        a = MO::preg(toReg(a));
    }
    if (def.isReg()) {
      // The left operand moves into the register of the result, unless the
      // result already took its register over.
      if (!(a.isReg() && a.reg == def.reg)) {
        if (commutative && b.isReg() && b.reg == def.reg)
          std::swap(a, b);
        else
          emit(X86::Op::Mov, def, a);
      }
      emit(op, def, b);
      return;
    }
    const Reg t = scratch();
    emit(X86::Op::Mov, MO::preg(t), a);
    emit(op, MO::preg(t), b);
    emit(X86::Op::Mov, def, MO::preg(t));
  }

  // dst = op a for an instruction that reads and writes its operand.
  void unary(X86::Op op, const MO &mdef, MO a) {
    const MO def = result(mdef);
    if (def.isNone())
      return;
    if (def.isReg()) {
      if (!(a.isReg() && a.reg == def.reg))
        emit(X86::Op::Mov, def, a);
      emit(op, def);
      return;
    }
    const Reg t = scratch();
    emit(X86::Op::Mov, MO::preg(t), a);
    emit(op, MO::preg(t));
    emit(X86::Op::Mov, def, MO::preg(t));
  }

  // The result of an instruction that lands in a fixed register.
  void moveResult(const MO &mdef, Reg from) {
    const MO def = result(mdef);
    if (!def.isNone() && !(def.isReg() && def.reg == from))
      emit(X86::Op::Mov, def, MO::preg(from));
  }

  // Sets the flags from a <pred> b, and tells the predicate that describes
  // them afterwards.
  ir::CmpPred compare(MO a, MO b, ir::CmpPred pred) {
    if (a.isSym())
      a = MO::preg(toReg(a));
    if (b.isSym())
      b = MO::preg(toReg(b));
    if (b.isImm() && b.imm == 0 && a.isReg()) {
      emit(X86::Op::Test, a, a);
      return pred;
    }
    if (a.isImm()) {
      if (!b.isImm()) {
        // The constant has to be on the right.
        std::swap(a, b);
        pred = ir::swapPredicate(pred);
      } else {
        a = MO::preg(toReg(a));
      }
    }
    if (a.isMem() && b.isMem())
      a = MO::preg(toReg(a));
    emit(X86::Op::Cmp, a, b);
    return pred;
  }

  const MFunction &fn_;
  const std::vector<VRegInfo> &info_;
  std::vector<X86> &out_;
  const Frame &frame_;
  uint8_t free_ = 0;      // holds nothing live: free for the instruction
  uint8_t stealable_ = 0; // holds something live that is not an operand
  uint8_t scratchRegisters_ = 0;
  std::vector<Reg> stolen_;
  bool failed_ = false;
};

// -----------------------------------------------------------------------
// Text
// -----------------------------------------------------------------------

std::string hex(uint32_t value) {
  char text[16];
  std::snprintf(text, sizeof text, "0%Xh", value);
  return text;
}

std::string regText(unsigned r, unsigned size) {
  if (size == 1)
    return byteRegName(static_cast<Reg>(r));
  if (size == 2) {
    static const char *const words[] = {"ax", "cx", "dx", "bx",
                                        "sp", "bp", "si", "di"};
    return words[r & 7];
  }
  return regName(static_cast<Reg>(r));
}

// A displacement: the symbol with its offset, or a number.  What follows
// registers is joined with a sign.
void appendDisplacement(std::string &text, int32_t symbol, int32_t displacement,
                        const TargetInfo &target, bool afterRegisters) {
  if (symbol >= 0) {
    if (afterRegisters)
      text += "+";
    text += target.symbols[symbol].name;
    afterRegisters = true;
  }
  if (displacement != 0 || !afterRegisters) {
    if (afterRegisters)
      text += displacement < 0 ? "-" : "+";
    text += hex(static_cast<uint32_t>(displacement < 0 ? -int64_t(displacement)
                                                       : displacement));
  }
}

std::string operandText(const MO &m, unsigned size, const TargetInfo &target) {
  switch (m.kind) {
  case MO::Kind::Reg:
    return regText(m.reg, size);
  case MO::Kind::Imm:
    return hex(static_cast<uint32_t>(m.imm));
  case MO::Kind::Sym: {
    std::string text = "OFFSET ";
    appendDisplacement(text, m.symbol, m.imm, target, false);
    return text;
  }
  case MO::Kind::Mem: {
    std::string text;
    if (size == 1)
      text = "BYTE PTR [";
    else if (size == 2)
      text = "WORD PTR [";
    else if (size == 4)
      text = "DWORD PTR [";
    else
      text = "[";
    bool registers = false;
    if (m.base != NoReg) {
      text += regName(static_cast<Reg>(m.base));
      registers = true;
    }
    if (m.index != NoReg) {
      if (registers)
        text += "+";
      text += regName(static_cast<Reg>(m.index));
      if (m.scale > 1)
        text += "*" + std::to_string(m.scale);
      registers = true;
    }
    if (m.symbol >= 0 || m.imm != 0 || !registers)
      appendDisplacement(text, m.symbol, m.imm, target, registers);
    return text + "]";
  }
  default:
    return "?";
  }
}

// The size a mov works with: that of its memory operand.
unsigned movSize(const X86 &x) {
  if (x.dst.isMem())
    return x.dst.width;
  if (x.src.isMem())
    return x.src.width;
  return 4;
}

std::string instructionText(const X86 &x, const TargetInfo &target,
                            const std::vector<int> &label) {
  const unsigned size = movSize(x);
  const auto operand = [&](const MO &m, unsigned s) {
    return operandText(m, s, target);
  };
  const std::string cond = conds[static_cast<int>(x.pred)];
  const std::string labelOf = "L$" + std::to_string(label[x.target]);
  switch (x.op) {
  case X86::Op::Mov:
    return "mov " + operand(x.dst, size) + ", " + operand(x.src, size);
  case X86::Op::Movzx8:
    return "movzx " + operand(x.dst, 4) + ", " + operand(x.src, 1);
  case X86::Op::Movzx16:
    return "movzx " + operand(x.dst, 4) + ", " + operand(x.src, 2);
  case X86::Op::Movsx8:
    return "movsx " + operand(x.dst, 4) + ", " + operand(x.src, 1);
  case X86::Op::Movsx16:
    return "movsx " + operand(x.dst, 4) + ", " + operand(x.src, 2);
  case X86::Op::Lea:
    return "lea " + operand(x.dst, 4) + ", " + operandText(x.src, 0, target);
  case X86::Op::Add:
    return "add " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Sub:
    return "sub " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::And:
    return "and " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Or:
    return "or " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Xor:
    return "xor " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Imul2:
    return "imul " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Imul1:
    return "imul " + operand(x.src, 4);
  case X86::Op::Imul3:
    return "imul " + operand(x.dst, 4) + ", " + operand(x.src, 4) + ", " +
           operand(x.aux, 4);
  case X86::Op::Cmp:
    return "cmp " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Test:
    return "test " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Jmp:
    return "jmp " + labelOf;
  case X86::Op::Jcc:
    return "j" + cond + " " + labelOf;
  case X86::Op::Setcc:
    return "set" + cond + " " + operand(x.dst, 1);
  case X86::Op::Cmov:
    return "cmov" + cond + " " + operand(x.dst, 4) + ", " + operand(x.src, 4);
  case X86::Op::Call:
    return "call " + target.symbols[x.symbol].name;
  case X86::Op::CallReg:
    return "call " + operand(x.dst, 4);
  case X86::Op::Push:
    return "push " + operand(x.dst, x.dst.isMem() ? x.dst.width : 4);
  case X86::Op::Pop:
    return "pop " + operand(x.dst, 4);
  case X86::Op::Ret:
    return "ret";
  case X86::Op::Neg:
    return "neg " + operand(x.dst, 4);
  case X86::Op::Not:
    return "not " + operand(x.dst, 4);
  case X86::Op::Shl:
    return "shl " + operand(x.dst, 4) + ", " + operand(x.src, 1);
  case X86::Op::Shr:
    return "shr " + operand(x.dst, 4) + ", " + operand(x.src, 1);
  case X86::Op::Sar:
    return "sar " + operand(x.dst, 4) + ", " + operand(x.src, 1);
  case X86::Op::Cdq:
    return "cdq";
  case X86::Op::Idiv:
    return "idiv " + operand(x.src, 4);
  case X86::Op::Div:
    return "div " + operand(x.src, 4);
  case X86::Op::Int3:
    return "int 3";
  }
  return "?";
}

// Removes the moves a register makes to itself.
void removeSelfMoves(std::vector<X86> &code) {
  code.erase(std::remove_if(code.begin(), code.end(),
                            [](const X86 &x) {
                              return x.op == X86::Op::Mov && x.dst.isReg() &&
                                     x.src.isReg() && x.dst.reg == x.src.reg;
                            }),
             code.end());
}

// A comparison made into a 0 or 1 and then tested against 0:
//
//   cmp a, b / setcc r8 / movzx r, r8 / test r, r / jcc
//
// setcc and movzx leave the flags of the cmp alone, so the jump can read
// those, and the test goes.
void foldTests(std::vector<X86> &code) {
  for (size_t i = 2; i + 1 < code.size(); ++i) {
    const X86 &test = code[i];
    const X86 &extend = code[i - 1];
    const X86 &set = code[i - 2];
    const X86 &jump = code[i + 1];
    if (test.op != X86::Op::Test || !test.dst.isReg() || !test.src.isReg() ||
        test.dst.reg != test.src.reg)
      continue;
    if (extend.op != X86::Op::Movzx8 || !extend.dst.isReg() ||
        !extend.src.isReg() || extend.dst.reg != test.dst.reg ||
        extend.src.reg != test.dst.reg)
      continue;
    if (set.op != X86::Op::Setcc || !set.dst.isReg() ||
        set.dst.reg != test.dst.reg)
      continue;
    if (jump.op != X86::Op::Jcc ||
        (jump.pred != ir::CmpPred::NE && jump.pred != ir::CmpPred::EQ))
      continue;
    code[i + 1].pred =
        jump.pred == ir::CmpPred::NE ? set.pred : ir::invertPredicate(set.pred);
    code.erase(code.begin() + static_cast<long>(i));
    break;
  }
}

void peephole(std::vector<X86> &code) {
  removeSelfMoves(code);
  foldTests(code);
}

} // namespace

bool emitFunction(ir::Module &module, ir::Function &fn, TargetInfo &target,
                  std::string &out, int &nextLabel, std::string &error) {
  MFunction mfn;
  if (!selectFunction(module, fn, target, mfn, error))
    return false;
  const bool debug = std::getenv("BAGEL_DEBUG_MIR") != nullptr;
  if (debug) {
    std::fprintf(stderr, "--- %s, before allocation\n", fn.name.c_str());
    dumpMIR(mfn, nullptr);
  }
  std::vector<VRegInfo> info;
  allocateRegisters(mfn, info);
  if (debug) {
    std::fprintf(stderr, "--- %s, after allocation\n", fn.name.c_str());
    dumpMIR(mfn, &info);
  }

  Frame frame;
  int below = 0;
  bool calls = false;
  for (const FrameObject &object : mfn.frameObjects)
    below = std::min(below, object.offset);
  for (const MBlock &block : mfn.blocks)
    for (const MI &mi : block.insts)
      calls = calls || mi.op == MI::Op::Call;
  frame.bytes = -below + mfn.spillBytes;
  // Expansion may use a free callee-saved register as a temporary even when
  // no virtual register was assigned to it. Discover these before laying out
  // the frame, so every return restores the caller's value.
  uint8_t scratchRegisters = 0;
  for (const MBlock &block : mfn.blocks) {
    std::vector<X86> preview;
    Expander expander(mfn, info, preview, frame);
    for (const MI &mi : block.insts)
      expander.expand(mi);
    scratchRegisters =
        static_cast<uint8_t>(scratchRegisters | expander.scratchRegisters());
  }
  for (Reg r : {EBX, ESI, EDI}) {
    bool used = (scratchRegisters & regBit(r)) != 0;
    for (unsigned v = 8; v < info.size() && !used; ++v)
      used = info[v].reg == r;
    if (used)
      frame.saved[frame.savedCount++] = r;
  }
  // The saved registers come below the slots: where instruction selection
  // put those does not depend on how many registers end up saved.
  frame.savedAt = -frame.bytes;
  // On entry ESP is 8 below a multiple of 16 (the return address and EBP
  // were pushed); the arguments of a call then make up the 16.
  frame.reserved = frame.bytes + 4 * static_cast<int>(frame.savedCount);
  if (calls)
    while (frame.reserved % 16 != 8)
      frame.reserved += 4;

  const size_t count = mfn.blocks.size();
  std::vector<std::vector<X86>> code(count);
  bool failed = false;
  for (size_t b = 0; b < count; ++b) {
    Expander expander(mfn, info, code[b], frame);
    for (const MI &mi : mfn.blocks[b].insts)
      expander.expand(mi);
    failed = failed || expander.failed();
    peephole(code[b]);
  }
  if (failed) {
    error =
        "in function '" + fn.name + "': no register was left for a temporary";
    return false;
  }

  std::string signature =
      "; " + typeName(fn.returnType()) + " @" + fn.name + "(";
  for (size_t i = 0; i < fn.type->params.size(); ++i)
    signature += (i ? ", " : "") + typeName(fn.type->params[i]);
  signature += ")";
  out += signature + "\n";
  out += target.symbols[target.symbol(&fn)].name + " PROC\n";

  std::vector<int> label(count);
  std::vector<bool> targeted(count, false);
  for (size_t b = 0; b < count; ++b) {
    label[b] = nextLabel++;
    for (const X86 &x : code[b])
      if (x.op == X86::Op::Jmp || x.op == X86::Op::Jcc)
        targeted[x.target] = true;
  }

  const auto line = [&](const std::string &text) { out += "  " + text + "\n"; };
  for (size_t b = 0; b < count; ++b) {
    const std::vector<X86> &insts = code[b];
    if (b == 0) {
      std::vector<X86> prologue;
      Expander(mfn, info, prologue, frame).prologue();
      for (const X86 &x : prologue)
        line(instructionText(x, target, label));
    }
    if (targeted[b])
      out += "L$" + std::to_string(label[b]) + ":\n";
    const bool hasNext = b + 1 < count;
    for (size_t i = 0; i < insts.size(); ++i) {
      const X86 &x = insts[i];
      if (x.op == X86::Op::Jmp && hasNext && x.target == b + 1)
        continue; // the next block is where it goes anyway
      // A conditional jump with the jump for the other way after it is
      // written as one jump when either way is the next block.
      const bool tail = hasNext && i + 2 == insts.size() &&
                        x.op == X86::Op::Jcc && insts.back().op == X86::Op::Jmp;
      if (tail) {
        if (insts.back().target == b + 1) {
          line(instructionText(x, target, label));
        } else if (x.target == b + 1) {
          X86 inverted = x;
          inverted.pred = ir::invertPredicate(x.pred);
          inverted.target = insts.back().target;
          line(instructionText(inverted, target, label));
        } else {
          line(instructionText(x, target, label));
          line(instructionText(insts.back(), target, label));
        }
        break;
      }
      line(instructionText(x, target, label));
    }
  }
  out += target.symbols[target.symbol(&fn)].name + " ENDP\n\n";
  return true;
}

} // namespace backend

// Instruction selection: the IR of one function becomes machine instructions
// with virtual registers.
//
// Addresses are not computed where the getelementptr instructions sit.  A
// load or store folds the whole chain of getelementptr operations that
// feeds it into one x86 addressing mode, [base + index * scale + displacement],
// when there is one, and into a short sum otherwise; a getelementptr whose
// value is needed as such (it is passed to a call or stored) is materialized
// with lea where it is defined.
//
// Arguments stay in the stack slots the caller put them in and are read
// from there.  Phi nodes are resolved into copies on the incoming edges
// once the whole function is selected.

#include "backend/ISel.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <unordered_map>

namespace backend {

namespace {

using Op = MI::Op;

bool isNarrow(const ir::Type *type) {
  return type->isInt() && type->bits < 32;
}

bool isSignedPred(ir::CmpPred pred) {
  return pred == ir::CmpPred::SGT || pred == ir::CmpPred::SGE ||
         pred == ir::CmpPred::SLT || pred == ir::CmpPred::SLE;
}

bool hasLiveUses(const ir::Instruction *inst) {
  for (const ir::Use &use : inst->uses)
    if (use.user->isLive() && use.user->operands[use.index] == inst)
      return true;
  return false;
}

const ir::ConstantInt *constantOf(const ir::Value *v) {
  return v && v->vkind == ir::ValueKind::ConstantInt
             ? static_cast<const ir::ConstantInt *>(v)
             : nullptr;
}

int32_t svalOf(const ir::Constant *c) {
  return static_cast<int32_t>(static_cast<const ir::ConstantInt *>(c)->sval());
}

// A pointer value as an address: base + sum of index * factor + constant.
struct AddressForm {
  const ir::Value *base = nullptr; // the pointer the address is built on
  const ir::Instruction *alloca = nullptr; // ... which is this stack slot
  bool hasBase = false;
  bool global = false;
  std::vector<std::pair<const ir::Value *, int64_t>> terms;
  int64_t constant = 0;
  bool valid = true;

  void setBase(const ir::Value *v) {
    if (hasBase) {
      valid = false;
      return;
    }
    hasBase = true;
    base = v;
  }
};

struct Condition {
  ir::CmpPred pred = ir::CmpPred::NE;
  MO lhs, rhs;               // the branch is taken on lhs <pred> rhs
  std::optional<bool> known; // the outcome, when it is a constant
};

class Lowering {
public:
  Lowering(ir::Module &module, ir::Function &fn, TargetInfo &target,
           MFunction &out, std::string &error)
      : module_(module), fn_(fn), target_(target), out_(out), error_(error) {}

  bool run() {
    order_ = ir::reachableBlocks(&fn_);
    for (unsigned i = 0; i < fn_.args.size(); ++i)
      argIndex_[fn_.args[i]] = i;
    for (ir::Block *block : order_) {
      blockOf_[block] = static_cast<unsigned>(out_.blocks.size());
      out_.blocks.emplace_back();
      out_.blocks.back().ir = block;
    }
    planAddresses();
    for (ir::Block *block : order_) {
      current_ = blockOf_[block];
      insertAt_ = -1;
      for (ir::Instruction *inst : block->insts)
        if (!select(inst))
          return false;
      if (out_.blocks[current_].insts.empty() ||
          !out_.blocks[current_].insts.back().isTerminator())
        return fail("block '" + block->name + "' has no terminator");
    }
    if (!lowerPhis())
      return false;
    int pos = 0;
    for (MBlock &block : out_.blocks)
      for (MI &mi : block.insts)
        mi.pos = pos++;
    return true;
  }

private:
  // The user keeps the names of the IR and of the x86 side apart: "def" is
  // the result of an instruction, "uses" its operands.
  unsigned newVReg() { return out_.newVReg(); }

  bool fail(const std::string &message) {
    error_ = "in function '" + fn_.name + "': " + message;
    return false;
  }

  // True when a value of this type fits in a 32-bit register.
  bool checkWidth(const ir::Type *type) {
    if (type->isPointer())
      return true;
    if (!type->isInt() || type->bits > 32)
      return fail("values of type '" + typeName(type) +
                  "' are not supported by the 32-bit back end");
    return true;
  }

  // -----------------------------------------------------------------------
  // Emission
  // -----------------------------------------------------------------------

  MI &emit(Op op, unsigned def, std::vector<MO> uses,
           const ir::Instruction *origin) {
    MI mi;
    mi.op = op;
    mi.def = def == NoReg ? MO::none() : MO::vreg(def);
    mi.uses = std::move(uses);
    mi.origin = origin;
    constrain(mi);
    auto &insts = out_.blocks[current_].insts;
    if (insertAt_ < 0) {
      insts.push_back(std::move(mi));
      return insts.back();
    }
    const auto at = insts.begin() + insertAt_;
    ++insertAt_;
    return *insts.insert(at, std::move(mi));
  }

  // The register constraints that follow from the operation.
  void constrain(MI &mi) {
    const uint8_t eaxEdx = static_cast<uint8_t>((1u << EAX) | (1u << EDX));
    // By default the result may take the register of an operand that dies
    // at the instruction, the first one.
    mi.coalesce = mi.uses.empty() ? 0 : 1;
    switch (mi.op) {
    case Op::Div:
    case Op::DivU:
    case Op::Rem:
    case Op::RemU:
    case Op::MulH:
      // EAX and EDX hold the dividend, the remainder and the result; the
      // right operand is read only after they are written.
      mi.lateClobber = eaxEdx;
      mi.earlyClobber = eaxEdx;
      mi.readFirst = 1;
      mi.defHint = (mi.op == Op::Rem || mi.op == Op::RemU || mi.op == Op::MulH)
                       ? EDX
                       : EAX; // the result of MulH comes out in EDX as well
      mi.defAvoid = (mi.op == Op::Div || mi.op == Op::DivU) ? regBit(EDX) : 0;
      mi.coalesce = 0;
      break;
    case Op::Call:
      mi.lateClobber = VolatileMask;
      mi.defAvoid = static_cast<uint8_t>(regBit(ECX) | regBit(EDX));
      mi.defHint = EAX;
      mi.coalesce = 0;
      break;
    case Op::Shl:
    case Op::Shr:
    case Op::Sar:
      if (!mi.uses[1].isImm()) {
        // The count goes through ECX.
        mi.lateClobber = regBit(ECX);
        mi.defAvoid = regBit(ECX);
      }
      break;
    case Op::Cmov:
      mi.coalesce = 1u << 2; // the value for "true"
      break;
    case Op::Add:
    case Op::Mul:
    case Op::And:
    case Op::Or:
    case Op::Xor:
      mi.coalesce = 3;
      break;
    case Op::Lea:
    case Op::Load:
    case Op::Store:
    case Op::Setcc:
    case Op::Jcc:
    case Op::Jmp:
    case Op::Ret:
    case Op::Trap:
      mi.coalesce = 0;
      break;
    default:
      break;
    }
  }

  // -----------------------------------------------------------------------
  // Values
  // -----------------------------------------------------------------------

  unsigned vregFor(const ir::Value *v) {
    const auto it = vregs_.find(v);
    if (it != vregs_.end())
      return it->second;
    const unsigned number = newVReg();
    vregs_.emplace(v, number);
    return number;
  }

  static int32_t argumentOffset(unsigned index) {
    return static_cast<int32_t>(8 + 4 * index);
  }

  // An operand that holds the value: an immediate, a stack slot, a global
  // address or a virtual register.
  MO value(const ir::Value *v) {
    switch (v->vkind) {
    case ir::ValueKind::ConstantInt:
      return MO::ofImm(static_cast<int32_t>(
          static_cast<const ir::ConstantInt *>(v)->sval()));
    case ir::ValueKind::ConstantExpr: {
      const auto *expr = static_cast<const ir::ConstantExpr *>(v);
      return MO::sym(target_.symbol(expr->global),
                     static_cast<int32_t>(expr->offset));
    }
    case ir::ValueKind::Global:
      return MO::sym(target_.symbol(v), 0);
    case ir::ValueKind::Function:
      return MO::sym(target_.symbol(v), 0);
    case ir::ValueKind::ConstantNull:
    case ir::ValueKind::ConstantUndef:
    case ir::ValueKind::ConstantPoison:
    case ir::ValueKind::ConstantZero:
      // Any value is a valid reading of these; zero is used.
      return MO::ofImm(0);
    case ir::ValueKind::Argument: {
      const auto *arg = static_cast<const ir::Argument *>(v);
      if (isNarrow(arg->type)) {
        // The upper bits of a narrow parameter are not defined, so the
        // value is read back with its own width.
        MO load = MO::mem(static_cast<unsigned>(ir::typeSize(arg->type)));
        load.base = EBP;
        load.imm = argumentOffset(argIndex_.at(arg));
        const unsigned t = newVReg();
        emit(Op::Load, t, {load}, nullptr);
        return MO::vreg(t);
      }
      MO slot = MO::mem();
      slot.base = EBP;
      slot.imm = argumentOffset(argIndex_.at(arg));
      return slot;
    }
    case ir::ValueKind::Instruction: {
      const auto *inst = static_cast<const ir::Instruction *>(v);
      if (inst->op == ir::Opcode::BitCast)
        return value(inst->operand(0)); // the same bits
      if (inst->op == ir::Opcode::Alloca ||
          (inst->op == ir::Opcode::GetElementPtr && !materialized_.count(inst)))
        return addressInRegister(v);
      return MO::vreg(vregFor(v));
    }
    default:
      return MO::ofImm(0);
    }
  }

  // The address a stack slot or a getelementptr that has no instruction
  // of its own denotes, in a register.
  MO addressInRegister(const ir::Value *v) {
    const unsigned t = newVReg();
    emit(Op::Lea, t, {address(v)}, nullptr);
    return MO::vreg(t);
  }

  // The value in a virtual register.
  MO inRegister(const ir::Value *v) {
    MO m = value(v);
    if (m.isVReg())
      return m;
    const unsigned t = newVReg();
    if (m.isSym()) {
      MO address = MO::mem();
      address.symbol = m.symbol;
      address.imm = m.imm;
      emit(Op::Lea, t, {address}, nullptr);
    } else {
      emit(Op::Copy, t, {m}, nullptr);
    }
    return MO::vreg(t);
  }

  // -----------------------------------------------------------------------
  // Addresses
  // -----------------------------------------------------------------------

  // Splits a pointer value into the form above.  A getelementptr that has
  // to exist as a value ends the chain, unless the chain is the one that
  // computes that value (`own`).
  void collect(const ir::Value *v, AddressForm &form, bool own = false) {
    switch (v->vkind) {
    case ir::ValueKind::ConstantExpr: {
      const auto *expr = static_cast<const ir::ConstantExpr *>(v);
      form.setBase(expr->global);
      form.global = true;
      form.constant += expr->offset;
      return;
    }
    case ir::ValueKind::Global:
      form.setBase(v);
      form.global = true;
      return;
    case ir::ValueKind::ConstantNull:
    case ir::ValueKind::ConstantUndef:
    case ir::ValueKind::ConstantPoison:
    case ir::ValueKind::ConstantZero:
      return; // no base
    case ir::ValueKind::Argument:
    case ir::ValueKind::Function:
      form.setBase(v);
      return;
    case ir::ValueKind::Instruction: {
      const auto *inst = static_cast<const ir::Instruction *>(v);
      switch (inst->op) {
      case ir::Opcode::Alloca:
        form.setBase(v);
        form.alloca = inst;
        return;
      case ir::Opcode::BitCast:
        collect(inst->operand(0), form);
        return;
      case ir::Opcode::GetElementPtr:
        break;
      default:
        form.setBase(v);
        return;
      }
      if (!own && materialized_.count(inst)) {
        form.setBase(v);
        return;
      }
      collect(inst->operand(0), form);
      if (!form.valid)
        return;
      // The first index steps over whole objects, the later ones into them.
      const ir::Type *type = inst->srcTy;
      for (unsigned i = 1; i < inst->operands.size(); ++i) {
        int64_t step;
        if (i == 1) {
          step = static_cast<int64_t>(ir::typeSize(type));
        } else {
          if (!type->isArray()) {
            form.valid = false; // no struct types here
            return;
          }
          step = static_cast<int64_t>(ir::typeSize(type->elem));
          type = type->elem;
        }
        if (step <= 0 || step > 0x3fffffff) {
          form.valid = false;
          return;
        }
        const ir::Value *index = inst->operand(i);
        if (const ir::ConstantInt *c = constantOf(index)) {
          form.constant += c->sval() * step;
        } else {
          form.terms.emplace_back(index, step);
        }
      }
      if (form.constant < INT32_MIN || form.constant > INT32_MAX)
        form.valid = false;
      return;
    }
    default:
      form.valid = false;
    }
  }

  // Decides which getelementptr instructions have to exist as values: one
  // does when anything else than a load, a store or another such chain
  // uses it, or when its indices lead through a type that has no address
  // form here.
  void planAddresses() {
    for (bool changed = true; changed;) {
      changed = false;
      for (ir::Block *block : order_)
        for (ir::Instruction *inst : block->insts) {
          if (inst->op != ir::Opcode::GetElementPtr ||
              materialized_.count(inst))
            continue;
          bool material = false;
          for (const ir::Use &use : inst->uses) {
            if (!use.user->isLive())
              continue;
            const ir::Instruction *user = use.user;
            const bool memory =
                (user->op == ir::Opcode::Load && use.index == 0) ||
                (user->op == ir::Opcode::Store && use.index == 1);
            const bool chain = user->op == ir::Opcode::GetElementPtr &&
                               use.index == 0 && !materialized_.count(user);
            if (!memory && !chain) {
              material = true;
              break;
            }
          }
          if (!material) {
            AddressForm form;
            collect(inst, form, true);
            material = !form.valid;
          }
          if (material) {
            materialized_.insert(inst);
            changed = true;
          }
        }
    }
  }

  int32_t slotOffset(const ir::Instruction *alloca) const {
    for (const FrameObject &object : out_.frameObjects)
      if (object.alloca == alloca)
        return object.offset;
    return 0;
  }

  // Computes the sum of the variable terms into one virtual register.
  // `scale` is the factor that is left to the addressing mode.
  unsigned
  sumTerms(const std::vector<std::pair<const ir::Value *, int64_t>> &terms,
           int64_t &scale) {
    scale = 8;
    while (scale > 1) {
      bool divides = true;
      for (const auto &term : terms)
        divides = divides && term.second % scale == 0;
      if (divides)
        break;
      scale /= 2;
    }
    struct Part {
      unsigned reg;
      int64_t factor;
    };
    std::vector<Part> parts;
    for (const auto &term : terms)
      parts.push_back(Part{inRegister(term.first).reg, term.second / scale});

    // One lea adds two terms whose factors differ by 2, 4 or 8:
    // a * (s * c) + b * c == (a * s + b) * c.
    for (bool again = true; again;) {
      again = false;
      for (size_t i = 0; i < parts.size() && !again; ++i)
        for (size_t j = 0; j < parts.size() && !again; ++j) {
          if (i == j)
            continue;
          for (int64_t s = 2; s <= 8 && !again; s *= 2) {
            if (parts[i].factor != parts[j].factor * s)
              continue;
            MO sum = MO::mem();
            sum.base = parts[j].reg;
            sum.index = parts[i].reg;
            sum.scale = static_cast<unsigned>(s);
            const unsigned t = newVReg();
            emit(Op::Lea, t, {sum}, nullptr);
            parts[j].reg = t;
            parts.erase(parts.begin() + static_cast<long>(i));
            again = true;
          }
        }
    }

    if (parts.size() == 1) {
      if (parts[0].factor == 1)
        return parts[0].reg;
      const unsigned t = newVReg();
      emit(Op::Mul, t,
           {MO::vreg(parts[0].reg),
            MO::ofImm(static_cast<int32_t>(parts[0].factor))},
           nullptr);
      return t;
    }
    unsigned acc = NoReg;
    for (size_t i = 0; i < parts.size(); ++i) {
      const MO operand = MO::vreg(parts[i].reg);
      const int64_t factor = parts[i].factor;
      if (acc == NoReg) {
        if (factor == 1) {
          acc = parts[i].reg;
          continue;
        }
        acc = newVReg();
        emit(Op::Mul, acc, {operand, MO::ofImm(static_cast<int32_t>(factor))},
             nullptr);
        continue;
      }
      const unsigned t = newVReg();
      if (factor == 1) {
        emit(Op::Add, t, {MO::vreg(acc), operand}, nullptr);
      } else if (factor == 2 || factor == 4 || factor == 8) {
        MO sum = MO::mem();
        sum.base = acc;
        sum.index = parts[i].reg;
        sum.scale = static_cast<unsigned>(factor);
        emit(Op::Lea, t, {sum}, nullptr);
      } else {
        const unsigned product = newVReg();
        emit(Op::Mul, product,
             {operand, MO::ofImm(static_cast<int32_t>(factor))}, nullptr);
        emit(Op::Add, t, {MO::vreg(acc), MO::vreg(product)}, nullptr);
      }
      acc = t;
    }
    return acc;
  }

  // A memory operand for the object a pointer points to, or, with `own`, for
  // the address a getelementptr instruction computes itself.
  MO address(const ir::Value *ptr, bool own = false) {
    AddressForm form;
    collect(ptr, form, own);
    if (!form.valid)
      return MO::mem(); // not reached: planAddresses() materialized the chain
    MO m = MO::mem();
    m.imm = static_cast<int32_t>(form.constant);
    if (form.hasBase) {
      if (form.global) {
        m.symbol = target_.symbol(form.base);
      } else if (form.alloca) {
        m.base = EBP;
        m.imm += slotOffset(form.alloca);
      } else {
        m.base = inRegister(form.base).reg;
      }
    }
    if (!form.terms.empty()) {
      int64_t scale = 1;
      m.index = sumTerms(form.terms, scale);
      m.scale = static_cast<unsigned>(scale);
    }
    return m;
  }

  // The address a pointer value denotes, in a register.
  MO addressValue(const ir::Value *ptr) { return callArgument(ptr); }

  // -----------------------------------------------------------------------
  // Instructions
  // -----------------------------------------------------------------------

  bool select(ir::Instruction *inst) {
    if (folded_.count(inst))
      return true; // folded into the branch or select that uses it
    const bool dead = !hasLiveUses(inst);
    switch (inst->op) {
    case ir::Opcode::Alloca:
      return selectAlloca(inst, dead);
    case ir::Opcode::Load:
      return selectLoad(inst, dead);
    case ir::Opcode::Store:
      return selectStore(inst);
    case ir::Opcode::GetElementPtr:
      if (dead || !materialized_.count(inst))
        return true;
      emit(Op::Lea, vregFor(inst), {address(inst, true)}, inst);
      return true;
    case ir::Opcode::Ret:
      emit(Op::Ret, NoReg,
           inst->operands.empty() ? std::vector<MO>{}
                                  : std::vector<MO>{value(inst->operand(0))},
           inst);
      return true;
    case ir::Opcode::Br:
      emit(Op::Jmp, NoReg, {}, inst).target = blockOf_.at(inst->blocks[0]);
      return true;
    case ir::Opcode::CondBr:
      return selectBranch(inst);
    case ir::Opcode::Switch:
      return selectSwitch(inst);
    case ir::Opcode::Unreachable:
      emit(Op::Trap, NoReg, {}, inst);
      return true;
    case ir::Opcode::Phi:
      return true; // lowerPhis()
    case ir::Opcode::Call:
      return selectCall(inst, dead);
    case ir::Opcode::BitCast:
      return true; // the same value under another type
    case ir::Opcode::PtrToInt:
    case ir::Opcode::IntToPtr:
      if (dead)
        return true;
      emit(Op::Copy, vregFor(inst), {value(inst->operand(0))}, inst);
      return true;
    case ir::Opcode::ZExt:
    case ir::Opcode::SExt:
    case ir::Opcode::Trunc:
      return selectCast(inst, dead);
    case ir::Opcode::ICmp:
      return selectCompare(inst, dead);
    case ir::Opcode::Select:
      return selectSelect(inst, dead);
    default:
      break;
    }
    if (ir::isBinaryOp(inst->op))
      return selectBinary(inst, dead);
    return fail("unsupported instruction '" +
                std::string(opcodeName(inst->op)) + "'");
  }

  bool selectAlloca(ir::Instruction *inst, bool dead) {
    if (dead)
      return true;
    if (inst->operands.size() > 1 ||
        (inst->operands.size() == 1 && !constantOf(inst->operand(0))))
      return fail("arrays of run-time size are not supported on the stack");
    uint64_t size = ir::typeSize(inst->srcTy);
    if (size == 0)
      size = 4;
    size = (size + 3) & ~uint64_t(3);
    frameBytes_ += static_cast<int32_t>(size);
    FrameObject object;
    object.alloca = inst;
    object.offset = -frameBytes_;
    object.size = static_cast<uint32_t>(size);
    out_.frameObjects.push_back(object);
    return true;
  }

  bool selectLoad(ir::Instruction *inst, bool dead) {
    if (dead)
      return true;
    if (!checkWidth(inst->type))
      return false;
    const unsigned width = static_cast<unsigned>(ir::typeSize(inst->type));
    if (width == 0)
      return fail("aggregate values are not supported by the back end");
    MO m = address(inst->operand(0));
    m.width = width;
    // A load zero-extends, whatever the type of the value.
    emit(Op::Load, vregFor(inst), {m}, inst).width = width;
    return true;
  }

  bool selectStore(ir::Instruction *inst) {
    const ir::Value *stored = inst->operand(0);
    if (!stored->type->isPointer() && !checkWidth(stored->type))
      return false;
    const unsigned width =
        stored->type->isPointer()
            ? 4
            : static_cast<unsigned>(ir::typeSize(stored->type));
    MO m = address(inst->operand(1));
    m.width = width;
    MO source = value(stored);
    if (source.isSym())
      source = inRegister(stored);
    else if (source.isImm() && width < 4)
      source = MO::ofImm(source.imm & (width == 1 ? 0xff : 0xffff));
    emit(Op::Store, NoReg, {source, m}, inst).width = width;
    return true;
  }

  // d = a op b on 32-bit registers.  A narrow result is cut back to the
  // width of its type.
  void emitBinary(ir::Instruction *inst, Op op, unsigned d, MO a, MO b,
                  unsigned bits) {
    bool mask = bits < 32;
    switch (op) {
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Shr:
    case Op::Rem:
    case Op::RemU:
    case Op::Div:
    case Op::DivU:
      mask = false;
      break;
    default:
      break;
    }
    const unsigned result = mask ? newVReg() : d;
    emit(op, result, {a, b}, inst);
    if (mask)
      emit(Op::And, d, {MO::vreg(result), MO::ofImm((1 << bits) - 1)}, inst);
  }

  MO signExtend(MO m, unsigned bits) {
    if (m.isImm())
      return MO::ofImm(static_cast<int32_t>(bits == 8
                                                ? static_cast<int8_t>(m.imm)
                                                : static_cast<int16_t>(m.imm)));
    const unsigned t = newVReg();
    emit(Op::MovSx, t, {m}, nullptr).width = bits / 8;
    return MO::vreg(t);
  }

  bool selectBinary(ir::Instruction *inst, bool dead) {
    const ir::Type *type = inst->type;
    if (!checkWidth(type))
      return false;
    const ir::ConstantInt *lc = constantOf(inst->operand(0));
    const ir::ConstantInt *rc = constantOf(inst->operand(1));
    if (lc && rc) {
      if (ir::Constant *folded = ir::foldBinOp(module_, inst->op, lc, rc)) {
        if (!dead)
          emit(Op::Copy, vregFor(inst), {MO::ofImm(svalOf(folded))}, inst);
        return true;
      }
    }
    if (dead)
      return true;
    const unsigned d = vregFor(inst);
    const unsigned bits = type->bits;

    // The identities; a division by zero stays what it is.
    if (rc) {
      const int64_t r = rc->sval();
      bool identity = false;
      bool isFixed = false;
      switch (inst->op) {
      case ir::Opcode::Add:
      case ir::Opcode::Sub:
      case ir::Opcode::Xor:
      case ir::Opcode::Or:
      case ir::Opcode::Shl:
      case ir::Opcode::LShr:
      case ir::Opcode::AShr:
        identity = r == 0;
        break;
      case ir::Opcode::Mul:
      case ir::Opcode::SDiv:
      case ir::Opcode::UDiv:
        identity = r == 1;
        isFixed = inst->op == ir::Opcode::Mul && r == 0;
        break;
      case ir::Opcode::SRem:
      case ir::Opcode::URem:
        isFixed = r == 1 || r == -1;
        break;
      case ir::Opcode::And:
        identity = r == -1;
        isFixed = r == 0;
        break;
      default:
        break;
      }
      if (identity) {
        emit(Op::Copy, d, {value(inst->operand(0))}, inst);
        return true;
      }
      if (isFixed) {
        emit(Op::Copy, d, {MO::ofImm(0)}, inst);
        return true;
      }
    }
    if (lc && inst->op == ir::Opcode::Mul) {
      // Multiplication commutes; the constant goes to the right.
      emitBinary(inst, Op::Mul, d, value(inst->operand(1)),
                 value(inst->operand(0)), bits);
      return true;
    }

    MO a = value(inst->operand(0));
    MO b = value(inst->operand(1));
    switch (inst->op) {
    case ir::Opcode::Add:
      emitBinary(inst, Op::Add, d, a, b, bits);
      return true;
    case ir::Opcode::Sub:
      if (lc && lc->sval() == 0) {
        emit(Op::Neg, d, {b}, inst);
        return true;
      }
      emitBinary(inst, Op::Sub, d, a, b, bits);
      return true;
    case ir::Opcode::Mul:
      emitBinary(inst, Op::Mul, d, a, b, bits);
      return true;
    case ir::Opcode::And:
    case ir::Opcode::Or:
    case ir::Opcode::Xor:
      emitBinary(inst,
                 inst->op == ir::Opcode::And  ? Op::And
                 : inst->op == ir::Opcode::Or ? Op::Or
                                              : Op::Xor,
                 d, a, b, bits);
      return true;
    case ir::Opcode::SDiv:
    case ir::Opcode::UDiv:
    case ir::Opcode::SRem:
    case ir::Opcode::URem: {
      const bool isSigned =
          inst->op == ir::Opcode::SDiv || inst->op == ir::Opcode::SRem;
      if (isSigned && isNarrow(type)) {
        a = signExtend(a, bits);
        b = signExtend(b, bits);
      }
      const Op op = inst->op == ir::Opcode::SDiv   ? Op::Div
                    : inst->op == ir::Opcode::UDiv ? Op::DivU
                    : inst->op == ir::Opcode::SRem ? Op::Rem
                                                   : Op::RemU;
      unsigned result = d;
      if (isNarrow(type)) {
        result = newVReg();
      }
      if (isSigned && b.isImm() && b.imm != 0 &&
          constantDivision(op, result, a, b.imm, inst)) {
        if (result != d)
          emit(Op::And, d, {MO::vreg(result), MO::ofImm((1 << bits) - 1)},
               inst);
        return true;
      }
      if (b.isImm()) {
        const unsigned t = newVReg();
        emit(Op::Copy, t, {b}, inst);
        b = MO::vreg(t);
      }
      emit(op, result, {a, b}, inst);
      if (result != d)
        emit(Op::And, d, {MO::vreg(result), MO::ofImm((1 << bits) - 1)}, inst);
      return true;
    }
    case ir::Opcode::Shl:
    case ir::Opcode::LShr:
    case ir::Opcode::AShr: {
      const Op op = inst->op == ir::Opcode::Shl    ? Op::Shl
                    : inst->op == ir::Opcode::LShr ? Op::Shr
                                                   : Op::Sar;
      if (isNarrow(type)) {
        // The count counts modulo the width, and an arithmetic shift needs
        // the sign of the value.
        if (b.isImm())
          b = MO::ofImm(b.imm & (bits - 1));
        else {
          const unsigned t = newVReg();
          emit(Op::And, t, {b, MO::ofImm(bits - 1)}, inst);
          b = MO::vreg(t);
        }
        if (op == Op::Sar) {
          a = signExtend(a, bits);
          const unsigned result = newVReg();
          emit(Op::Sar, result, {a, b}, inst);
          emit(Op::And, d, {MO::vreg(result), MO::ofImm((1 << bits) - 1)},
               inst);
          return true;
        }
      }
      emitBinary(inst, op, d, a, b, bits);
      return true;
    }
    default:
      break;
    }
    return fail("unsupported binary operator");
  }

  // Division and remainder by a constant, without the divider.  A power of
  // two shifts, with the bits the shift would cut off a negative dividend
  // added back first, which is what rounds the quotient toward zero.  Any
  // other constant multiplies by its magic reciprocal (Granlund and
  // Montgomery): the smallest s with A = ceil(2^(32+s) / |d|) that fits in
  // 32 bits and stays near enough that no dividend is misjudged.  The high
  // half of A * x over 32+s bits is x / |d| to within one, and the sign of
  // x makes the difference up.  False when the caller has to keep the
  // divider after all.
  bool constantDivision(Op op, unsigned result, const MO &x, int32_t divisor,
                        ir::Instruction *origin) {
    if (op != Op::Div && op != Op::Rem)
      return false;
    const uint32_t ad = divisor < 0 ? 0u - static_cast<uint32_t>(divisor)
                                    : static_cast<uint32_t>(divisor);
    unsigned q = NoReg;
    if (ad <= 1) {
      // The identities of 1 and -1; the caller's own identities only look
      // after the positive one.
      if (op == Op::Rem) {
        emit(Op::Copy, result, {MO::ofImm(0)}, origin);
        return true;
      }
      if (divisor == 1) {
        emit(Op::Copy, result, {x}, origin);
        return true;
      }
      emit(Op::Neg, result, {x}, origin);
      return true;
    }
    if ((ad & (ad - 1)) == 0) {
      const unsigned k = __builtin_ctz(ad);
      const unsigned sign = newVReg();
      emit(Op::Sar, sign, {x, MO::ofImm(31)}, origin);
      const unsigned low = newVReg();
      emit(Op::And, low,
           {MO::vreg(sign),
            MO::ofImm(static_cast<int32_t>((uint32_t(1) << k) - 1))},
           origin);
      const unsigned sum = newVReg();
      emit(Op::Add, sum, {x, MO::vreg(low)}, origin);
      q = newVReg();
      emit(Op::Sar, q, {MO::vreg(sum), MO::ofImm(static_cast<int32_t>(k))},
           origin);
    } else {
      uint64_t A = 0;
      unsigned s = 0;
      bool found = false;
      for (; s < 32; ++s) {
        const uint64_t two = uint64_t(1) << (32 + s);
        A = (two + ad - 1) / ad;
        if (A >= (uint64_t(1) << 32))
          break; // a larger s only makes A larger
        const uint64_t delta = A * ad - two;
        if (delta == 0)
          continue; // only a power of two, which shifted above
        if (delta * ((uint64_t(1) << 31) - 1) < two) {
          found = true;
          break;
        }
      }
      if (!found)
        return false;
      const unsigned sign = newVReg();
      emit(Op::Sar, sign, {x, MO::ofImm(31)}, origin);
      const unsigned high = newVReg();
      emit(Op::MulH, high, {x, MO::ofImm(static_cast<int32_t>(A))}, origin);
      unsigned t = high;
      if (A >= (uint64_t(1) << 31)) {
        // M is negative in 32 bits, and the high half of its product with
        // x is short of the high half of A's by exactly x; the wrapping
        // add makes that up.
        t = newVReg();
        emit(Op::Add, t, {MO::vreg(high), x}, origin);
      }
      if (s > 0) {
        const unsigned shifted = newVReg();
        emit(Op::Sar, shifted,
             {MO::vreg(t), MO::ofImm(static_cast<int32_t>(s))}, origin);
        t = shifted;
      }
      q = newVReg();
      emit(Op::Sub, q, {MO::vreg(t), MO::vreg(sign)}, origin);
    }
    if (divisor < 0) {
      const unsigned n = newVReg();
      emit(Op::Neg, n, {MO::vreg(q)}, origin);
      q = n;
    }
    if (op == Op::Div) {
      emit(Op::Copy, result, {MO::vreg(q)}, origin);
      return true;
    }
    // The remainder is what the quotient leaves: x - q * d, with the
    // product taken as |d| * q.  A constant with its sign bit set is out
    // of the range an immediate can take signed, and |d| = 2^31 is past
    // even that, which a shift takes care of.
    const uint32_t adU = divisor < 0 ? 0u - static_cast<uint32_t>(divisor)
                                     : static_cast<uint32_t>(divisor);
    const unsigned product = newVReg();
    if (adU == 0x80000000u) {
      emit(Op::Shl, product, {MO::vreg(q), MO::ofImm(31)}, origin);
    } else {
      emit(Op::Mul, product,
           {MO::vreg(q), MO::ofImm(static_cast<int32_t>(adU))}, origin);
    }
    // x - q * (±|d|): minus when d is positive, plus when it is not.
    emit(divisor < 0 ? Op::Add : Op::Sub, result, {x, MO::vreg(product)},
         origin);
    return true;
  }

  bool selectCompare(ir::Instruction *inst, bool dead) {
    if (dead)
      return true;
    // A comparison that only a branch or a select in the same block reads
    // is folded into it.
    if (inst->uses.size() == 1) {
      const ir::Use &use = inst->uses[0];
      if (use.user->isLive() && use.index == 0 &&
          use.user->parent == inst->parent && use.user->operands[0] == inst &&
          (use.user->op == ir::Opcode::CondBr ||
           use.user->op == ir::Opcode::Select)) {
        folded_.insert(inst);
        return true;
      }
    }
    const ir::ConstantInt *lc = constantOf(inst->operand(0));
    const ir::ConstantInt *rc = constantOf(inst->operand(1));
    if (lc && rc) {
      if (ir::Constant *folded = ir::foldICmp(module_, inst->pred, lc, rc)) {
        emit(Op::Copy, vregFor(inst),
             {MO::ofImm(folded->vkind == ir::ValueKind::ConstantInt
                            ? svalOf(folded)
                            : 0)},
             inst);
        return true;
      }
    }
    const ir::Type *operandType = inst->operand(0)->type;
    if (!checkWidth(operandType))
      return false;
    MO a = value(inst->operand(0));
    MO b = value(inst->operand(1));
    if (isSignedPred(inst->pred) && isNarrow(operandType)) {
      a = signExtend(a, operandType->bits);
      b = signExtend(b, operandType->bits);
    }
    MI &mi = emit(Op::Setcc, vregFor(inst), {a, b}, inst);
    mi.pred = inst->pred;
    return true;
  }

  bool selectCast(ir::Instruction *inst, bool dead) {
    if (dead)
      return true;
    const ir::Value *src = inst->operand(0);
    if (!checkWidth(inst->type) || !checkWidth(src->type))
      return false;
    const unsigned d = vregFor(inst);
    if (const ir::ConstantInt *c = constantOf(src)) {
      if (ir::Constant *folded =
              ir::foldCast(module_, inst->op, c, inst->type)) {
        emit(Op::Copy, d, {MO::ofImm(svalOf(folded))}, inst);
        return true;
      }
    }
    const unsigned from = src->type->bits;
    MO m = value(src);
    switch (inst->op) {
    case ir::Opcode::ZExt:
      // Narrow values are zero-extended in their registers already.
      emit(Op::Copy, d, {m}, inst);
      return true;
    case ir::Opcode::SExt:
      if (from == 1)
        emit(Op::Neg, d, {m}, inst); // 0 or 1 becomes 0 or -1
      else
        emit(Op::MovSx, d, {m}, inst).width = from / 8;
      return true;
    case ir::Opcode::Trunc:
      if (from == inst->type->bits)
        emit(Op::Copy, d, {m}, inst);
      else
        emit(Op::And, d, {m, MO::ofImm((1 << inst->type->bits) - 1)}, inst);
      return true;
    default:
      return false;
    }
  }

  bool selectSelect(ir::Instruction *inst, bool dead) {
    if (dead)
      return true;
    if (!checkWidth(inst->type))
      return false;
    Condition cond = condition(inst->operand(0));
    const unsigned d = vregFor(inst);
    if (cond.known) {
      emit(Op::Copy, d, {value(inst->operand(*cond.known ? 1 : 2))}, inst);
      return true;
    }
    MI &mi = emit(
        Op::Cmov, d,
        {cond.lhs, cond.rhs, value(inst->operand(1)), value(inst->operand(2))},
        inst);
    mi.pred = cond.pred;
    return true;
  }

  Condition condition(const ir::Value *c) {
    Condition cond;
    cond.lhs = MO::ofImm(0);
    cond.rhs = MO::ofImm(0);
    if (const ir::ConstantInt *ci = constantOf(c)) {
      cond.known = ci->sval() != 0;
      return cond;
    }
    if (c->vkind == ir::ValueKind::Instruction) {
      const auto *inst = static_cast<const ir::Instruction *>(c);
      if (folded_.count(inst)) {
        const ir::Type *type = inst->operand(0)->type;
        MO a = value(inst->operand(0));
        MO b = value(inst->operand(1));
        if (isSignedPred(inst->pred) && isNarrow(type)) {
          a = signExtend(a, type->bits);
          b = signExtend(b, type->bits);
        }
        cond.pred = inst->pred;
        cond.lhs = a;
        cond.rhs = b;
        return cond;
      }
    }
    cond.lhs = value(c);
    cond.rhs = MO::ofImm(0);
    return cond;
  }

  bool selectBranch(ir::Instruction *inst) {
    const unsigned trueBlock = blockOf_.at(inst->blocks[0]);
    const unsigned falseBlock = blockOf_.at(inst->blocks[1]);
    Condition cond = condition(inst->operand(0));
    if (cond.known) {
      emit(Op::Jmp, NoReg, {}, inst).target =
          *cond.known ? trueBlock : falseBlock;
      return true;
    }
    if (trueBlock == falseBlock) {
      emit(Op::Jmp, NoReg, {}, inst).target = trueBlock;
      return true;
    }
    MI &mi = emit(Op::Jcc, NoReg, {cond.lhs, cond.rhs}, inst);
    mi.pred = cond.pred;
    mi.target = trueBlock;
    MI &jmp = emit(Op::Jmp, NoReg, {}, inst);
    jmp.target = falseBlock;
    return true;
  }

  // A chain of comparisons, one new block per case.
  bool selectSwitch(ir::Instruction *inst) {
    if (!checkWidth(inst->operand(0)->type))
      return false;
    MO valueOp = inRegister(inst->operand(0));
    unsigned block = current_;
    for (size_t i = 1; i < inst->operands.size(); ++i) {
      const ir::ConstantInt *c = constantOf(inst->operand(i));
      if (!c)
        return fail("switch cases must be constants");
      MI &mi =
          emit(Op::Jcc, NoReg,
               {valueOp, MO::ofImm(static_cast<int32_t>(c->sval()))}, inst);
      mi.pred = ir::CmpPred::EQ;
      mi.target = blockOf_.at(inst->blocks[i]);
      const unsigned next = static_cast<unsigned>(out_.blocks.size());
      out_.blocks.emplace_back();
      emit(Op::Jmp, NoReg, {}, inst).target = next;
      block = next;
      current_ = next;
      insertAt_ = -1;
    }
    emit(Op::Jmp, NoReg, {}, inst).target = blockOf_.at(inst->blocks[0]);
    current_ = blockOf_.at(inst->parent);
    insertAt_ = -1;
    return true;
  }

  // A call argument: addresses of globals come through a register, since
  // push takes no relocated offset.
  MO callArgument(const ir::Value *v) {
    MO m = value(v);
    if (m.isSym())
      return inRegister(v);
    return m;
  }

  bool selectCall(ir::Instruction *inst, bool dead) {
    const ir::Value *callee = inst->operand(0);
    std::vector<MO> args;
    for (unsigned i = 1; i < inst->operands.size(); ++i) {
      const ir::Value *arg = inst->operand(i);
      if (!arg->type->isPointer() && !checkWidth(arg->type))
        return false;
      args.push_back(callArgument(arg));
    }

    if (callee->vkind != ir::ValueKind::Function) {
      // Indirect: the callee is the first operand.
      MO target = inRegister(callee);
      args.insert(args.begin(), target);
      MI &mi =
          emit(Op::Call, dead ? NoReg : vregFor(inst), std::move(args), inst);
      mi.symbol = -1;
      return true;
    }
    const auto *fn = static_cast<const ir::Function *>(callee);
    switch (fn->intrinsic()) {
    case ir::Intrinsic::MemSet:
      return selectMemSet(inst);
    case ir::Intrinsic::MemCpy:
    case ir::Intrinsic::MemMove:
      return selectMemCpy(inst, fn->intrinsic() == ir::Intrinsic::MemMove);
    case ir::Intrinsic::None:
      break;
    }
    if (fn->isIntrinsic())
      return fail("intrinsic '@" + fn->name + "' is not supported");
    // There is nothing to time on the target: the timing calls do nothing.
    if (fn->name == "_sysy_starttime" || fn->name == "_sysy_stoptime")
      return true;
    if (!fn->type->ret->isVoid() && !checkWidth(fn->type->ret))
      return false;
    MI &mi =
        emit(Op::Call, dead || fn->type->ret->isVoid() ? NoReg : vregFor(inst),
             std::move(args), inst);
    mi.symbol = target_.symbol(fn);
    target_.symbols[mi.symbol].used = true;
    return true;
  }

  // A small block of a known size is copied or filled instruction by
  // instruction; the rest goes through the helper procedure.
  bool selectMemSet(ir::Instruction *inst) {
    const ir::Value *dst = inst->operand(1);
    const ir::ConstantInt *length = constantOf(inst->operand(3));
    AddressForm form;
    collect(dst, form);
    if (length && form.valid && length->sval() > 0 && length->sval() <= 64) {
      const auto *fillValue = constantOf(inst->operand(2));
      const int32_t fill =
          fillValue ? static_cast<uint8_t>(fillValue->sval()) : 0;
      const int32_t word = fill * 0x01010101;
      const MO base = address(dst);
      int64_t rest = length->sval();
      for (int64_t offset = 0; rest >= 4; offset += 4, rest -= 4) {
        MO m = base;
        m.imm += static_cast<int32_t>(offset);
        emit(Op::Store, NoReg, {MO::ofImm(word), m}, inst).width = 4;
      }
      for (int64_t offset = length->sval() - rest; rest > 0; offset++, rest--) {
        MO m = base;
        m.imm += static_cast<int32_t>(offset);
        emit(Op::Store, NoReg, {MO::ofImm(fill), m}, inst).width = 1;
      }
      return true;
    }
    if (!length)
      if (!checkWidth(inst->operand(3)->type))
        return false;
    MI &mi = emit(
        Op::Call, NoReg,
        {addressValue(dst), value(inst->operand(2)), value(inst->operand(3))},
        inst);
    mi.symbol = target_.memsetSymbol;
    target_.needMemset = true;
    return true;
  }

  bool selectMemCpy(ir::Instruction *inst, bool move) {
    const ir::Value *dst = inst->operand(1);
    const ir::Value *src = inst->operand(2);
    const ir::ConstantInt *length = constantOf(inst->operand(3));
    AddressForm dstForm, srcForm;
    collect(dst, dstForm);
    collect(src, srcForm);
    if (length && dstForm.valid && srcForm.valid && length->sval() > 0 &&
        length->sval() <= 64) {
      const MO from = address(src);
      const MO to = address(dst);
      int64_t rest = length->sval();
      for (int64_t offset = 0; rest >= 4; offset += 4, rest -= 4) {
        const unsigned t = newVReg();
        MO read = from;
        read.imm += static_cast<int32_t>(offset);
        emit(Op::Load, t, {read}, inst).width = 4;
        MO write = to;
        write.imm += static_cast<int32_t>(offset);
        emit(Op::Store, NoReg, {MO::vreg(t), write}, inst).width = 4;
      }
      for (int64_t offset = length->sval() - rest; rest > 0; offset++, rest--) {
        const unsigned t = newVReg();
        MO read = from;
        read.imm += static_cast<int32_t>(offset);
        emit(Op::Load, t, {read}, inst).width = 1;
        MO write = to;
        write.imm += static_cast<int32_t>(offset);
        emit(Op::Store, NoReg, {MO::vreg(t), write}, inst).width = 1;
      }
      return true;
    }
    if (!length)
      if (!checkWidth(inst->operand(3)->type))
        return false;
    MI &mi = emit(
        Op::Call, NoReg,
        {addressValue(dst), addressValue(src), value(inst->operand(3))}, inst);
    mi.symbol = move ? target_.memmoveSymbol : target_.memcpySymbol;
    if (move)
      target_.needMemmove = true;
    else
      target_.needMemcpy = true;
    return true;
  }

  // -----------------------------------------------------------------------
  // Phi nodes
  // -----------------------------------------------------------------------

  bool lowerPhis() {
    // The copies of a phi belong on the edge they come in on.  An edge that
    // leaves a choice and joins others gets a block of its own.
    const size_t count = out_.blocks.size();
    std::vector<unsigned> predCount(count, 0);
    for (size_t b = 0; b < count; ++b) {
      std::vector<unsigned> succs;
      successors(out_.blocks[b], succs);
      for (unsigned s : succs)
        ++predCount[s];
    }
    struct Split {
      unsigned from, target;
      const ir::Block *ir;
    };
    std::vector<Split> splits;
    for (size_t b = 0; b < count; ++b) {
      std::vector<unsigned> succs;
      successors(out_.blocks[b], succs);
      if (succs.size() <= 1)
        continue;
      for (MI &mi : out_.blocks[b].insts)
        if ((mi.op == Op::Jcc || mi.op == Op::Jmp) &&
            predCount[mi.target] > 1) {
          const unsigned split =
              static_cast<unsigned>(out_.blocks.size() + splits.size());
          splits.push_back(
              Split{static_cast<unsigned>(b), mi.target, out_.blocks[b].ir});
          mi.target = split;
        }
    }
    for (const Split &split : splits) {
      out_.blocks.emplace_back();
      out_.blocks.back().ir = nullptr;
      splitPredIr_[static_cast<unsigned>(out_.blocks.size()) - 1] = split.ir;
      MI jmp;
      jmp.op = Op::Jmp;
      jmp.target = split.target;
      out_.blocks.back().insts.push_back(jmp);
    }

    for (size_t b = 0; b < out_.blocks.size(); ++b) {
      const MBlock &block = out_.blocks[b];
      const ir::Block *from = block.ir;
      if (!from) {
        const auto it = splitPredIr_.find(static_cast<unsigned>(b));
        if (it == splitPredIr_.end())
          continue;
        from = it->second;
      }
      std::vector<unsigned> succs;
      successors(block, succs);
      std::sort(succs.begin(), succs.end());
      succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
      for (unsigned s : succs) {
        const ir::Block *to = out_.blocks[s].ir;
        if (!to)
          continue; // a block made to carry copies: it has no phi nodes
        // What the phis of the successor take from this predecessor.
        std::vector<std::pair<unsigned, const ir::Value *>> copies;
        bool cycle = false;
        for (ir::Instruction *phi : to->insts) {
          if (phi->op != ir::Opcode::Phi)
            break;
          if (!hasLiveUses(phi))
            continue;
          const ir::Value *incoming = nullptr;
          for (size_t i = 0; i < phi->blocks.size(); ++i)
            if (phi->blocks[i] == from) {
              incoming = phi->operands[i];
              break;
            }
          if (!incoming)
            return fail("phi node in '" + to->name + "' has no value for '" +
                        from->name + "'");
          copies.emplace_back(vregFor(phi), incoming);
          if (incoming->vkind == ir::ValueKind::Instruction &&
              static_cast<const ir::Instruction *>(incoming)->parent == to)
            cycle = true; // the phis read each other's results
        }
        if (copies.empty())
          continue;

        current_ = static_cast<unsigned>(b);
        insertAt_ = static_cast<int>(block.insts.size());
        for (size_t i = 0; i < block.insts.size(); ++i)
          if (block.insts[i].isTerminator()) {
            insertAt_ = static_cast<int>(i);
            break;
          }
        if (!cycle) {
          for (const auto &copy : copies)
            emit(Op::Copy, copy.first, {value(copy.second)}, nullptr);
        } else {
          // All the values are read before any result is written.
          std::vector<unsigned> temps;
          for (const auto &copy : copies) {
            const unsigned t = newVReg();
            emit(Op::Copy, t, {value(copy.second)}, nullptr);
            temps.push_back(t);
          }
          for (size_t i = 0; i < copies.size(); ++i)
            emit(Op::Copy, copies[i].first, {MO::vreg(temps[i])}, nullptr);
        }
        insertAt_ = -1;
      }
    }
    return true;
  }

  ir::Module &module_;
  ir::Function &fn_;
  TargetInfo &target_;
  MFunction &out_;
  std::string &error_;

  std::vector<ir::Block *> order_;
  std::unordered_map<const ir::Block *, unsigned> blockOf_;
  std::unordered_map<const ir::Argument *, unsigned> argIndex_;
  std::unordered_map<const ir::Value *, unsigned> vregs_;
  std::set<const ir::Instruction *> materialized_;
  std::set<const ir::Instruction *> folded_;
  std::unordered_map<unsigned, const ir::Block *> splitPredIr_;
  int frameBytes_ = 0;
  unsigned current_ = 0;
  int insertAt_ = -1;
};

} // namespace

void successors(const MBlock &block, std::vector<unsigned> &out) {
  for (const MI &mi : block.insts)
    if (mi.op == MI::Op::Jcc || mi.op == MI::Op::Jmp)
      out.push_back(mi.target);
}

bool selectFunction(ir::Module &module, ir::Function &fn, TargetInfo &target,
                    MFunction &out, std::string &error) {
  return Lowering(module, fn, target, out, error).run();
}

} // namespace backend

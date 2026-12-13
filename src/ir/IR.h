// In-memory LLVM IR.
//
// The project does not link against the LLVM libraries, so it keeps its own
// small model of the subset of LLVM IR that a SysY program needs: integer and
// pointer types, arrays, the usual arithmetic / compare / memory / branch
// instructions, and the memset / memcpy / memmove intrinsics.
//
// The front end builds a Module and prints it as textual LLVM IR; the back end
// parses that text back into a Module and lowers it to x86.

#pragma once

#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ir {

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

enum class TypeKind { Void, Int, Pointer, Array, Function };

struct Type {
  TypeKind kind;
  unsigned bits = 0; // Int: bit width
  // Array: element type.  Pointer: pointee type, or null for the opaque
  // "ptr" of newer LLVM releases (all pointers are 4 bytes here anyway).
  Type *elem = nullptr;
  uint64_t count = 0;         // Array: number of elements
  Type *ret = nullptr;        // Function: return type
  std::vector<Type *> params; // Function: parameter types
  bool varArg = false;        // Function: variadic

  bool isVoid() const { return kind == TypeKind::Void; }
  bool isInt() const { return kind == TypeKind::Int; }
  bool isPointer() const { return kind == TypeKind::Pointer; }
  bool isArray() const { return kind == TypeKind::Array; }
  bool isFunction() const { return kind == TypeKind::Function; }
  bool isAggregate() const { return kind == TypeKind::Array; }
};

// Types are uniqued, so structural equality is pointer equality.
class TypeContext {
public:
  Type *getVoid();
  Type *getInt(unsigned bits);
  // A pointer type carries its pointee, as the textual IR is written in the
  // typed-pointer dialect that every LLVM release from 14 on accepts.
  Type *getPointer(Type *pointee);
  Type *getArray(Type *elem, uint64_t count);
  Type *getFunction(Type *ret, std::vector<Type *> params, bool varArg = false);

private:
  std::vector<std::unique_ptr<Type>> owned_;
};

std::string typeName(const Type *type);

// Size and alignment of a type on the 32-bit x86 target, in bytes.
uint64_t typeSize(const Type *type);
uint64_t typeAlign(const Type *type);

// Byte offset of a getelementptr with all-constant indices: the first index
// steps whole `srcTy` objects, later ones step into it.
int64_t gepConstantOffset(const Type *srcTy,
                          const std::vector<int64_t> &indices);

// ---------------------------------------------------------------------------
// Instructions
// ---------------------------------------------------------------------------

enum class Opcode {
  // Terminators
  Ret,
  Br,
  CondBr,
  Switch,
  Unreachable,
  // Memory
  Alloca,
  Load,
  Store,
  GetElementPtr,
  // Integer arithmetic (wrapping unless flagged nsw / nuw)
  Add,
  Sub,
  Mul,
  SDiv,
  UDiv,
  SRem,
  URem,
  And,
  Or,
  Xor,
  Shl,
  LShr,
  AShr,
  // Comparison
  ICmp,
  // Calls
  Call,
  // Casts
  ZExt,
  SExt,
  Trunc,
  PtrToInt,
  IntToPtr,
  BitCast,
  // SSA
  Phi,
  Select,
};

enum class CmpPred { EQ, NE, UGT, UGE, ULT, ULE, SGT, SGE, SLT, SLE };

// Instruction flags, kept only so that printed IR keeps them.
enum Flag : unsigned {
  FlagNSW = 1u << 0,
  FlagNUW = 1u << 1,
  FlagExact = 1u << 2,
  FlagInbounds = 1u << 3,
};

bool isTerminator(Opcode op);
bool isBinaryOp(Opcode op);
bool isCast(Opcode op);
// Opcodes that never produce a value: store, br, ret, unreachable.
bool isVoidOp(Opcode op);
const char *opcodeName(Opcode op);
const char *predName(CmpPred pred);
// The predicate that gives the same result with both operands swapped.
CmpPred swapPredicate(CmpPred pred);
// The predicate that gives the opposite result.
CmpPred invertPredicate(CmpPred pred);

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

enum class ValueKind {
  ConstantInt,
  ConstantNull,
  ConstantUndef,  // undef
  ConstantPoison, // poison
  ConstantZero,   // "zeroinitializer"
  ConstantArray,  // "[T v, T v, ...]"
  ConstantExpr,   // constant getelementptr expression
  Argument,
  Instruction,
  Block,
  Global,
  Function,
};

enum class Linkage { External, Internal, Private };

struct Instruction;
struct GlobalVariable;

// One use of a value: operand `index` of `user`.
struct Use {
  Instruction *user;
  unsigned index;
};

struct Value {
  virtual ~Value() = default;

  ValueKind vkind;
  Type *type = nullptr;
  std::string name; // text after '%' / '@'; empty for unnamed values
  unsigned id = 0;  // number of an unnamed value
  std::vector<Use> uses;

  bool isConstant() const { return vkind <= ValueKind::ConstantExpr; }

  void addUse(Instruction *user, unsigned index) {
    uses.push_back(Use{user, index});
  }

  void removeUse(Instruction *user, unsigned index) {
    for (size_t i = 0; i < uses.size(); ++i) {
      if (uses[i].user == user && uses[i].index == index) {
        uses[i] = uses.back();
        uses.pop_back();
        return;
      }
    }
  }

  // Operands of instructions that were removed from their block keep stale
  // use-list entries; callers must check Instruction::isLive() on the users.
  bool hasUse() const { return !uses.empty(); }
};

struct Constant : Value {};
struct ConstantInt : Constant {
  uint64_t value = 0; // two's complement, truncated to type->bits bits

  int64_t sval() const {
    if (type->bits == 0 || type->bits >= 64)
      return static_cast<int64_t>(value);
    unsigned shift = 64 - type->bits;
    return static_cast<int64_t>(value << shift) >> shift;
  }
};
struct ConstantNull : Constant {};   // ptr null
struct ConstantUndef : Constant {};  // undef
struct ConstantPoison : Constant {}; // poison
struct ConstantZero : Constant {};   // zeroinitializer
struct ConstantArray : Constant {
  std::vector<Constant *> elems;
};
// "getelementptr inbounds (T, T* @g, i32 0, i32 k)": the address of a
// constant position inside a global object, kept as a byte offset.
struct ConstantExpr : Constant {
  Opcode op = Opcode::GetElementPtr; // only GetElementPtr is supported
  Type *srcTy = nullptr;             // type of the global object
  GlobalVariable *global = nullptr;
  // Indices for printing: [0, i1, i2, ...] down the dimensions of an array
  // object, or [k] for a scalar one, when the offset falls on element
  // boundaries; empty otherwise, and the address is written in bytes.
  std::vector<int64_t> indices;
  int64_t offset = 0; // byte offset of the address
};

struct Block;

struct Argument : Value {};

// Every instruction is one struct; the meaning of the fields depends on the
// opcode:
//
//   Ret           operands = [value] or []
//   Br            blocks   = [dest]
//   CondBr        operands = [cond], blocks = [trueDest, falseDest]
//   Switch        operands = [cond, caseValue...], blocks = [default, dest...]
//   Alloca        srcTy    = allocated type
//   Load          operands = [ptr]
//   Store         operands = [value, ptr]
//   GetElementPtr srcTy    = source element type,
//                 operands = [ptr, index...]
//   binary op     operands = [lhs, rhs]
//   ICmp          pred,    operands = [lhs, rhs]
//   Call          operands = [callee, args...]
//   cast          operands = [value]
//   Phi           operands = [incoming...], blocks = [incomingBlock...]
//   Select        operands = [cond, trueValue, falseValue]
struct Instruction : Value {
  Opcode op;
  Block *parent = nullptr; // null once removed from its block
  std::vector<Value *> operands;
  std::vector<Block *> blocks;
  Type *srcTy = nullptr;
  CmpPred pred = CmpPred::EQ;
  unsigned flags = 0;
  unsigned align = 0;

  bool hasFlag(unsigned flag) const { return (flags & flag) != 0; }
  Value *operand(unsigned i) const { return operands[i]; }

  void setOperand(unsigned i, Value *v) {
    Value *old = operands[i];
    if (old == v)
      return;
    if (old)
      old->removeUse(this, i);
    operands[i] = v;
    if (v)
      v->addUse(this, i);
  }

  // Fill the operands of a freshly created instruction.
  void initOperands(std::vector<Value *> vals) {
    operands = std::move(vals);
    for (unsigned i = 0; i < operands.size(); ++i)
      if (operands[i])
        operands[i]->addUse(this, i);
  }

  // Unlink the instruction from the use lists of its operands.
  void dropAllReferences() {
    for (unsigned i = 0; i < operands.size(); ++i)
      if (operands[i]) {
        operands[i]->removeUse(this, i);
        operands[i] = nullptr;
      }
  }

  // Still inside a block of its function.
  bool isLive() const { return parent != nullptr; }

  bool isBinaryOp() const { return ir::isBinaryOp(op); }
  bool isTerminator() const { return ir::isTerminator(op); }
  bool isCast() const { return ir::isCast(op); }
};

struct Function;

struct Block : Value {
  Function *parent = nullptr;
  std::vector<Instruction *> insts;

  bool empty() const { return insts.empty(); }
  bool terminated() const {
    return !insts.empty() && insts.back()->isTerminator();
  }
  Instruction *terminator() const {
    return terminated() ? insts.back() : nullptr;
  }
};

enum class Intrinsic { None, MemSet, MemCpy, MemMove };

struct Function : Value {
  bool isDeclaration = false;
  Linkage linkage = Linkage::External;
  std::vector<Argument *> args;
  std::vector<Block *> blocks;

  bool isIntrinsic() const { return name.rfind("llvm.", 0) == 0; }
  Intrinsic intrinsic() const;
  Type *returnType() const { return type->ret; }
  Block *entry() const { return blocks.empty() ? nullptr : blocks[0]; }
};

struct GlobalVariable : Value {
  Type *valueType = nullptr; // type of the object the pointer points to
  Constant *init = nullptr;  // null for an external declaration
  bool isConstant = false;
  Linkage linkage = Linkage::External;

  bool isDeclaration() const { return init == nullptr; }
};

// ---------------------------------------------------------------------------
// Module: owns every type, constant and value
// ---------------------------------------------------------------------------

class Module {
public:
  Module();

  // Types.
  Type *voidTy;
  Type *i1Ty, *i8Ty, *i16Ty, *i32Ty, *i64Ty;
  Type *pointerTo(Type *pointee) { return types_.getPointer(pointee); }
  Type *intType(unsigned bits);
  Type *arrayType(Type *elem, uint64_t count);
  Type *functionType(Type *ret, std::vector<Type *> params,
                     bool varArg = false);

  // Interned constants: equal constants are the same object.
  Constant *getInt(Type *type, uint64_t value);
  Constant *getZeroInit(Type *type);
  Constant *getNull(Type *ptrType);
  // Interned "address of global + offset" constant of pointer type `ptrType`.
  Constant *getGlobalOffset(Type *ptrType, GlobalVariable *global,
                            int64_t offset);
  Constant *getUndef(Type *type);
  Constant *getPoison(Type *type);
  Constant *getArray(Type *type, std::vector<Constant *> elems);

  // Globals, functions, blocks and instructions.  The Module owns them all.
  GlobalVariable *createGlobal(const std::string &name, Type *valueType,
                               Constant *init, bool isConstant,
                               Linkage linkage = Linkage::External);
  Function *createFunction(Type *ret, std::vector<Type *> params,
                           const std::string &name);
  Argument *createArgument(Function *fn, Type *type, const std::string &name);
  Block *createBlock(Function *fn, const std::string &name);
  // A new instruction that is not attached to a block yet.
  Instruction *createInstruction(Opcode op, Type *type);
  // Appends a copy of `src` (operands included) to the end of `block`.
  Instruction *cloneInto(Instruction *src, Block *block);

  Function *getFunction(const std::string &name) const;
  GlobalVariable *getGlobal(const std::string &name) const;

  // Remove an instruction from its block and drop its operand references.
  // The object itself stays alive until the Module is destroyed.
  void eraseInstruction(Instruction *inst);

  std::vector<GlobalVariable *> globals;
  std::vector<Function *> functions;
  std::string sourceFilename;

private:
  template <typename T>
  T *add(std::unique_ptr<T> v) {
    owned_.push_back(std::move(v));
    return static_cast<T *>(owned_.back().get());
  }

  TypeContext types_;
  std::vector<std::unique_ptr<Value>> owned_;
  std::map<std::pair<const Type *, uint64_t>, ConstantInt *> intConstants_;
  std::map<const Type *, ConstantZero *> zeroConstants_;
  std::map<const Type *, ConstantUndef *> undefConstants_;
  std::map<const Type *, ConstantPoison *> poisonConstants_;
  std::map<std::pair<const Type *, std::vector<const Constant *>>,
           ConstantArray *>
      arrayConstants_;
  std::map<const Type *, ConstantNull *> nullConstants_;
  std::map<std::tuple<const GlobalVariable *, int64_t, const Type *>,
           ConstantExpr *>
      globalOffsets_;
};

// Replace every use of `from` by `to`.
void replaceAllUsesWith(Value *from, Value *to);

// The blocks reachable from the entry block, in reverse postorder.
std::vector<Block *> reachableBlocks(Function *fn);
// Erases every block that the entry block cannot reach.
void removeUnreachableBlocks(Function *fn);

// Constant folding.  Return null when the result is not a compile-time
// constant (division by zero, for instance).
Constant *foldBinOp(Module &module, Opcode op, const ConstantInt *lhs,
                    const ConstantInt *rhs);
Constant *foldICmp(Module &module, CmpPred pred, const ConstantInt *lhs,
                   const ConstantInt *rhs);
Constant *foldCast(Module &module, Opcode op, const ConstantInt *value,
                   Type *type);

// ---------------------------------------------------------------------------
// Textual output
// ---------------------------------------------------------------------------

// Text of a value reference: "%x", "%0", "@g", or a constant's value.
std::string valueName(const Value *v);

// "<type> <value>" for a constant, or just the reference for an SSA value.
std::string valueText(const Value *v);

// Number the unnamed blocks and temporaries of a function in sequence, so
// that the printed IR is well formed.
void renumberUnnamed(Function *fn);

// Text of a whole instruction, without the leading indentation.
std::string instructionText(const Instruction *inst);

void printModule(const Module &module, std::ostream &out);

} // namespace ir

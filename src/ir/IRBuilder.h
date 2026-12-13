// Helpers for building IR inside a Module.
//
// The Builder owns the "current function / current block" state of a
// front-end walk and keeps names unique.  Simple algebraic operations on two
// constants are folded so that address arithmetic with constant indices does
// not produce dead instructions.

#pragma once

#include <set>
#include <string>
#include <vector>

#include "ir/IR.h"

namespace ir {

class Builder {
public:
  explicit Builder(Module &module) : module_(module) {}

  // Declares a function, or returns the existing one with that name.
  Function *getOrDeclareFunction(const std::string &name, Type *ret,
                                 std::vector<Type *> params);
  GlobalVariable *defineGlobal(const std::string &name, Type *valueType,
                               Constant *init, bool isConstant,
                               Linkage linkage = Linkage::External);
  // A module-level name that is not in use yet ("<base>", "<base>.1", ...).
  std::string uniqueGlobalName(const std::string &base);

  // Starts a function definition and makes its entry block current.
  Function *startFunction(Type *ret, std::vector<Type *> paramTypes,
                          const std::string &name,
                          const std::vector<std::string> &paramNames);
  // Finishes the current function: terminates a dangling final block, drops
  // unreachable blocks and lays the rest out in reverse postorder.
  void endFunction();

  // Appends a block to the current function under a unique name.
  Block *createBlock(const std::string &name);
  void setInsertPoint(Block *block) { insertBlock_ = block; }
  Block *getInsertBlock() const { return insertBlock_; }
  bool insertionBlockTerminated() const {
    return !insertBlock_ || insertBlock_->terminated();
  }
  // Adds a branch to `dest` when the insertion block is still open.
  void branchTo(Block *dest);

  // Instructions.  Each returns the instruction it created.
  // Alloca always goes into the entry block, after the allocas already there.
  Instruction *createAlloca(Type *type, const std::string &name = "");
  Instruction *createLoad(Type *type, Value *ptr);
  Instruction *createStore(Value *value, Value *ptr);
  Instruction *createGEP(Type *srcElemTy, Value *ptr,
                         std::vector<Value *> indices);
  // Returns a constant when both operands are constants.
  Value *createBinOp(Opcode op, Value *lhs, Value *rhs);
  Instruction *createICmp(CmpPred pred, Value *lhs, Value *rhs);
  // Returns a constant when the operand is one.
  Value *createCast(Opcode op, Value *value, Type *type);
  Instruction *createBr(Block *dest);
  Instruction *createCondBr(Value *cond, Block *ifTrue, Block *ifFalse);
  Instruction *createRet(Value *value = nullptr);
  Instruction *createUnreachable();
  Instruction *createCall(Function *callee, const std::vector<Value *> &args);

  // llvm.memset / llvm.memcpy with a length of type i32.
  void createMemSet(Value *ptr, uint8_t value, Value *size);
  void createMemCpy(Value *dst, Value *src, Value *size);

  Constant *i32(int64_t value) {
    return module_.getInt(module_.i32Ty,
                          static_cast<uint64_t>(static_cast<uint32_t>(value)));
  }

private:
  Instruction *insert(Instruction *inst);
  std::string uniqueName(const std::string &base);
  Function *getIntrinsic(const char *base);

  Module &module_;
  Function *function_ = nullptr;
  Block *insertBlock_ = nullptr;
  size_t entryAllocas_ = 0; // allocas already in the entry block
  std::set<std::string> usedNames_;
};

// Source identifiers can be arbitrarily long, but IR text readers choke on
// extreme names (LLVM's parser among them), so every emitted name is capped
// at a prefix plus a hash of the full name.
std::string sanitizedIdent(const std::string &name);

} // namespace ir

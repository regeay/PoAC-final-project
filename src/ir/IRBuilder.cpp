#include "ir/IRBuilder.h"

#include <algorithm>
#include <cassert>

namespace ir {

std::string sanitizedIdent(const std::string &name) {
  const size_t maxLen = 64; // prefix length, plus the hash below
  if (name.size() <= maxLen)
    return name;
  uint64_t hash = 1469598103934665603ull; // FNV-1a
  for (unsigned char c : name)
    hash = (hash ^ c) * 1099511628211ull;
  std::string result = name.substr(0, maxLen - 17) + "__";
  static const char *hex = "0123456789abcdef";
  for (int shift = 60; shift >= 0; shift -= 4)
    result += hex[(hash >> shift) & 15];
  return result;
}

Function *Builder::getOrDeclareFunction(const std::string &name, Type *ret,
                                        std::vector<Type *> params) {
  if (Function *fn = module_.getFunction(name))
    return fn;
  return module_.createFunction(ret, std::move(params), name);
}

std::string Builder::uniqueGlobalName(const std::string &base) {
  std::string name = sanitizedIdent(base);
  for (int suffix = 1; module_.getGlobal(name) || module_.getFunction(name);
       ++suffix)
    name = sanitizedIdent(base) + "." + std::to_string(suffix);
  return name;
}

GlobalVariable *Builder::defineGlobal(const std::string &name, Type *valueType,
                                      Constant *init, bool isConstant,
                                      Linkage linkage) {
  return module_.createGlobal(uniqueGlobalName(name), valueType, init,
                              isConstant, linkage);
}

Function *Builder::getIntrinsic(const char *name) {
  if (Function *fn = module_.getFunction(name))
    return fn;
  Type *i8ptr = module_.pointerTo(module_.i8Ty);
  if (std::string(name).rfind("llvm.memcpy.", 0) == 0)
    return module_.createFunction(
        module_.voidTy, {i8ptr, i8ptr, module_.i32Ty, module_.i1Ty}, name);
  return module_.createFunction(
      module_.voidTy, {i8ptr, module_.i8Ty, module_.i32Ty, module_.i1Ty}, name);
}

std::string Builder::uniqueName(const std::string &base) {
  std::string name = sanitizedIdent(base);
  for (int suffix = 1; !usedNames_.insert(name).second; ++suffix)
    name = sanitizedIdent(base) + "." + std::to_string(suffix);
  return name;
}

Function *Builder::startFunction(Type *ret, std::vector<Type *> paramTypes,
                                 const std::string &name,
                                 const std::vector<std::string> &paramNames) {
  function_ = module_.getFunction(name);
  if (!function_)
    function_ = module_.createFunction(ret, std::move(paramTypes),
                                       sanitizedIdent(name));
  function_->isDeclaration = false;
  function_->linkage = Linkage::External;

  usedNames_.clear();
  entryAllocas_ = 0;
  for (size_t i = 0; i < paramNames.size(); ++i) {
    std::string argName =
        paramNames[i].empty() ? std::string() : uniqueName(paramNames[i]);
    module_.createArgument(function_, function_->type->params[i], argName);
  }
  insertBlock_ = createBlock("entry");
  return function_;
}

void Builder::endFunction() {
  if (!function_)
    return;

  // Falling off the end of a function returns 0.
  if (insertBlock_ && !insertBlock_->terminated()) {
    Instruction *ret = module_.createInstruction(Opcode::Ret, module_.voidTy);
    if (!function_->returnType()->isVoid())
      ret->initOperands({i32(0)});
    insertBlock_->insts.push_back(ret);
    ret->parent = insertBlock_;
  }

  removeUnreachableBlocks(function_);
  // A reachable block never ends open; guard against it anyway.
  for (Block *block : function_->blocks)
    if (!block->terminated()) {
      Instruction *trap =
          module_.createInstruction(Opcode::Unreachable, module_.voidTy);
      block->insts.push_back(trap);
      trap->parent = block;
    }
  function_->blocks = reachableBlocks(function_);

  function_ = nullptr;
  insertBlock_ = nullptr;
  usedNames_.clear();
  entryAllocas_ = 0;
}

Block *Builder::createBlock(const std::string &name) {
  return module_.createBlock(function_, uniqueName(name));
}

void Builder::branchTo(Block *dest) {
  if (insertBlock_ && !insertBlock_->terminated())
    createBr(dest);
}

Instruction *Builder::insert(Instruction *inst) {
  assert(insertBlock_ && !insertBlock_->terminated() &&
         "instruction after a terminator");
  insertBlock_->insts.push_back(inst);
  inst->parent = insertBlock_;
  return inst;
}

Instruction *Builder::createAlloca(Type *type, const std::string &name) {
  Instruction *inst =
      module_.createInstruction(Opcode::Alloca, module_.pointerTo(type));
  inst->srcTy = type;
  if (!name.empty())
    inst->name = uniqueName(name);
  // Keep every alloca at the top of the entry block.
  Block *entry = function_->entry();
  entry->insts.insert(entry->insts.begin() + entryAllocas_, inst);
  ++entryAllocas_;
  inst->parent = entry;
  return inst;
}

Instruction *Builder::createLoad(Type *type, Value *ptr) {
  Instruction *inst = module_.createInstruction(Opcode::Load, type);
  inst->initOperands({ptr});
  return insert(inst);
}

Instruction *Builder::createStore(Value *value, Value *ptr) {
  Instruction *inst = module_.createInstruction(Opcode::Store, module_.voidTy);
  inst->initOperands({value, ptr});
  return insert(inst);
}

Instruction *Builder::createGEP(Type *srcElemTy, Value *ptr,
                                std::vector<Value *> indices) {
  // The first index steps whole srcElemTy objects, every further index steps
  // one element type further in, so the result points to srcElemTy with
  // (indices.size() - 1) levels peeled off.
  Type *pointee = srcElemTy;
  for (size_t i = 1; i < indices.size(); ++i) {
    assert(pointee->isArray() && "GEP index runs past the element type");
    pointee = pointee->elem;
  }
  indices.insert(indices.begin(), ptr);
  Instruction *inst = module_.createInstruction(Opcode::GetElementPtr,
                                                module_.pointerTo(pointee));
  inst->srcTy = srcElemTy;
  inst->flags = FlagInbounds;
  inst->initOperands(std::move(indices));
  return insert(inst);
}

Value *Builder::createBinOp(Opcode op, Value *lhs, Value *rhs) {
  if (lhs->vkind == ValueKind::ConstantInt &&
      rhs->vkind == ValueKind::ConstantInt)
    if (Constant *folded =
            foldBinOp(module_, op, static_cast<ConstantInt *>(lhs),
                      static_cast<ConstantInt *>(rhs)))
      return folded;
  Instruction *inst = module_.createInstruction(op, lhs->type);
  inst->initOperands({lhs, rhs});
  return insert(inst);
}

Instruction *Builder::createICmp(CmpPred pred, Value *lhs, Value *rhs) {
  Instruction *inst = module_.createInstruction(Opcode::ICmp, module_.i1Ty);
  inst->pred = pred;
  inst->initOperands({lhs, rhs});
  return insert(inst);
}

Value *Builder::createCast(Opcode op, Value *value, Type *type) {
  if (value->vkind == ValueKind::ConstantInt)
    if (Constant *folded =
            foldCast(module_, op, static_cast<ConstantInt *>(value), type))
      return folded;
  Instruction *inst = module_.createInstruction(op, type);
  inst->initOperands({value});
  return insert(inst);
}

Instruction *Builder::createBr(Block *dest) {
  Instruction *inst = module_.createInstruction(Opcode::Br, module_.voidTy);
  inst->blocks = {dest};
  return insert(inst);
}

Instruction *Builder::createCondBr(Value *cond, Block *ifTrue, Block *ifFalse) {
  Instruction *inst = module_.createInstruction(Opcode::CondBr, module_.voidTy);
  inst->initOperands({cond});
  inst->blocks = {ifTrue, ifFalse};
  return insert(inst);
}

Instruction *Builder::createRet(Value *value) {
  Instruction *inst = module_.createInstruction(Opcode::Ret, module_.voidTy);
  if (value)
    inst->initOperands({value});
  return insert(inst);
}

Instruction *Builder::createUnreachable() {
  Instruction *inst =
      module_.createInstruction(Opcode::Unreachable, module_.voidTy);
  return insert(inst);
}

Instruction *Builder::createCall(Function *callee,
                                 const std::vector<Value *> &args) {
  Instruction *inst =
      module_.createInstruction(Opcode::Call, callee->type->ret);
  std::vector<Value *> operands{callee};
  operands.insert(operands.end(), args.begin(), args.end());
  inst->initOperands(std::move(operands));
  return insert(inst);
}

void Builder::createMemSet(Value *ptr, uint8_t value, Value *size) {
  // The memory intrinsics take i8 pointers; the typed-pointer dialect needs
  // an explicit bitcast from the array pointer.
  if (ptr->type != module_.pointerTo(module_.i8Ty))
    ptr = createCast(Opcode::BitCast, ptr, module_.pointerTo(module_.i8Ty));
  Function *fn = getIntrinsic("llvm.memset.p0i8.i32");
  createCall(fn, {ptr, module_.getInt(module_.i8Ty, value), size,
                  module_.getInt(module_.i1Ty, 0)});
}

void Builder::createMemCpy(Value *dst, Value *src, Value *size) {
  Type *i8ptr = module_.pointerTo(module_.i8Ty);
  if (dst->type != i8ptr)
    dst = createCast(Opcode::BitCast, dst, i8ptr);
  if (src->type != i8ptr)
    src = createCast(Opcode::BitCast, src, i8ptr);
  Function *fn = getIntrinsic("llvm.memcpy.p0i8.p0i8.i32");
  createCall(fn, {dst, src, size, module_.getInt(module_.i1Ty, 0)});
}

} // namespace ir

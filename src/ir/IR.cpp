#include "ir/IR.h"

#include <algorithm>
#include <cassert>
#include <ostream>
#include <set>
#include <tuple>

namespace ir {

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

namespace {

Type *findOrCreateType(std::vector<std::unique_ptr<Type>> &owned,
                       const Type &proto) {
  for (const auto &t : owned)
    if (t->kind == proto.kind && t->bits == proto.bits &&
        t->elem == proto.elem && t->count == proto.count &&
        t->ret == proto.ret && t->params == proto.params &&
        t->varArg == proto.varArg)
      return t.get();
  owned.push_back(std::make_unique<Type>(proto));
  return owned.back().get();
}

} // namespace

Type *TypeContext::getVoid() {
  Type proto{};
  proto.kind = TypeKind::Void;
  return findOrCreateType(owned_, proto);
}

Type *TypeContext::getInt(unsigned bits) {
  Type proto{};
  proto.kind = TypeKind::Int;
  proto.bits = bits;
  return findOrCreateType(owned_, proto);
}

Type *TypeContext::getPointer(Type *pointee) {
  Type proto{};
  proto.kind = TypeKind::Pointer;
  proto.elem = pointee;
  return findOrCreateType(owned_, proto);
}

Type *TypeContext::getArray(Type *elem, uint64_t count) {
  Type proto{};
  proto.kind = TypeKind::Array;
  proto.elem = elem;
  proto.count = count;
  return findOrCreateType(owned_, proto);
}

Type *TypeContext::getFunction(Type *ret, std::vector<Type *> params,
                               bool varArg) {
  Type proto{};
  proto.kind = TypeKind::Function;
  proto.ret = ret;
  proto.params = std::move(params);
  proto.varArg = varArg;
  return findOrCreateType(owned_, proto);
}

std::string typeName(const Type *type) {
  switch (type->kind) {
  case TypeKind::Void:
    return "void";
  case TypeKind::Int:
    return "i" + std::to_string(type->bits);
  case TypeKind::Pointer:
    return type->elem ? typeName(type->elem) + "*" : "ptr";
  case TypeKind::Array:
    return "[" + std::to_string(type->count) + " x " + typeName(type->elem) +
           "]";
  case TypeKind::Function: {
    std::string text = typeName(type->ret) + " (";
    for (size_t i = 0; i < type->params.size(); ++i) {
      if (i)
        text += ", ";
      text += typeName(type->params[i]);
    }
    if (type->varArg)
      text += type->params.empty() ? "..." : ", ...";
    return text + ")";
  }
  }
  return "<type>";
}

uint64_t typeSize(const Type *type) {
  switch (type->kind) {
  case TypeKind::Void:
    return 0;
  case TypeKind::Int:
    return (type->bits + 7) / 8;
  case TypeKind::Pointer:
    return 4;
  case TypeKind::Array:
    return type->count * typeSize(type->elem);
  case TypeKind::Function:
    return 4; // only meaningful as an address
  }
  return 0;
}

uint64_t typeAlign(const Type *type) {
  switch (type->kind) {
  case TypeKind::Void:
    return 1;
  case TypeKind::Int:
    if (type->bits <= 8)
      return 1;
    if (type->bits <= 16)
      return 2;
    return 4; // i64 has 4-byte alignment on x86-32
  case TypeKind::Pointer:
    return 4;
  case TypeKind::Array:
    return typeAlign(type->elem);
  case TypeKind::Function:
    return 4;
  }
  return 1;
}

int64_t gepConstantOffset(const Type *srcTy,
                          const std::vector<int64_t> &indices) {
  int64_t offset = indices.empty() ? 0 : indices[0] * typeSize(srcTy);
  const Type *type = srcTy;
  for (size_t i = 1; i < indices.size(); ++i) {
    if (type->isArray()) {
      offset += indices[i] * typeSize(type->elem);
      type = type->elem;
    }
    // Any other type has no inner structure to step into; a struct field
    // index would need field offsets, and structs are not supported.
  }
  return offset;
}

// ---------------------------------------------------------------------------
// Instructions
// ---------------------------------------------------------------------------

bool isTerminator(Opcode op) {
  return op == Opcode::Ret || op == Opcode::Br || op == Opcode::CondBr ||
         op == Opcode::Switch || op == Opcode::Unreachable;
}

bool isBinaryOp(Opcode op) {
  return op == Opcode::Add || op == Opcode::Sub || op == Opcode::Mul ||
         op == Opcode::SDiv || op == Opcode::UDiv || op == Opcode::SRem ||
         op == Opcode::URem || op == Opcode::And || op == Opcode::Or ||
         op == Opcode::Xor || op == Opcode::Shl || op == Opcode::LShr ||
         op == Opcode::AShr;
}

bool isCast(Opcode op) {
  return op == Opcode::ZExt || op == Opcode::SExt || op == Opcode::Trunc ||
         op == Opcode::PtrToInt || op == Opcode::IntToPtr ||
         op == Opcode::BitCast;
}

bool isVoidOp(Opcode op) {
  return isTerminator(op) || op == Opcode::Store;
}

const char *opcodeName(Opcode op) {
  switch (op) {
  case Opcode::Ret:
    return "ret";
  case Opcode::Br:
    return "br";
  case Opcode::CondBr:
    return "br i1";
  case Opcode::Switch:
    return "switch";
  case Opcode::Unreachable:
    return "unreachable";
  case Opcode::Alloca:
    return "alloca";
  case Opcode::Load:
    return "load";
  case Opcode::Store:
    return "store";
  case Opcode::GetElementPtr:
    return "getelementptr";
  case Opcode::Add:
    return "add";
  case Opcode::Sub:
    return "sub";
  case Opcode::Mul:
    return "mul";
  case Opcode::SDiv:
    return "sdiv";
  case Opcode::UDiv:
    return "udiv";
  case Opcode::SRem:
    return "srem";
  case Opcode::URem:
    return "urem";
  case Opcode::And:
    return "and";
  case Opcode::Or:
    return "or";
  case Opcode::Xor:
    return "xor";
  case Opcode::Shl:
    return "shl";
  case Opcode::LShr:
    return "lshr";
  case Opcode::AShr:
    return "ashr";
  case Opcode::ICmp:
    return "icmp";
  case Opcode::Call:
    return "call";
  case Opcode::ZExt:
    return "zext";
  case Opcode::SExt:
    return "sext";
  case Opcode::Trunc:
    return "trunc";
  case Opcode::PtrToInt:
    return "ptrtoint";
  case Opcode::IntToPtr:
    return "inttoptr";
  case Opcode::BitCast:
    return "bitcast";
  case Opcode::Phi:
    return "phi";
  case Opcode::Select:
    return "select";
  }
  return "?";
}

const char *predName(CmpPred pred) {
  switch (pred) {
  case CmpPred::EQ:
    return "eq";
  case CmpPred::NE:
    return "ne";
  case CmpPred::UGT:
    return "ugt";
  case CmpPred::UGE:
    return "uge";
  case CmpPred::ULT:
    return "ult";
  case CmpPred::ULE:
    return "ule";
  case CmpPred::SGT:
    return "sgt";
  case CmpPred::SGE:
    return "sge";
  case CmpPred::SLT:
    return "slt";
  case CmpPred::SLE:
    return "sle";
  }
  return "?";
}

CmpPred swapPredicate(CmpPred pred) {
  switch (pred) {
  case CmpPred::EQ:
  case CmpPred::NE:
    return pred;
  case CmpPred::UGT:
    return CmpPred::ULT;
  case CmpPred::UGE:
    return CmpPred::ULE;
  case CmpPred::ULT:
    return CmpPred::UGT;
  case CmpPred::ULE:
    return CmpPred::UGE;
  case CmpPred::SGT:
    return CmpPred::SLT;
  case CmpPred::SGE:
    return CmpPred::SLE;
  case CmpPred::SLT:
    return CmpPred::SGT;
  case CmpPred::SLE:
    return CmpPred::SGE;
  }
  return pred;
}

CmpPred invertPredicate(CmpPred pred) {
  switch (pred) {
  case CmpPred::EQ:
    return CmpPred::NE;
  case CmpPred::NE:
    return CmpPred::EQ;
  case CmpPred::UGT:
    return CmpPred::ULE;
  case CmpPred::UGE:
    return CmpPred::ULT;
  case CmpPred::ULT:
    return CmpPred::UGE;
  case CmpPred::ULE:
    return CmpPred::UGT;
  case CmpPred::SGT:
    return CmpPred::SLE;
  case CmpPred::SGE:
    return CmpPred::SLT;
  case CmpPred::SLT:
    return CmpPred::SGE;
  case CmpPred::SLE:
    return CmpPred::SGT;
  }
  return pred;
}

Intrinsic Function::intrinsic() const {
  if (!isIntrinsic())
    return Intrinsic::None;
  if (name.rfind("llvm.memset.", 0) == 0)
    return Intrinsic::MemSet;
  if (name.rfind("llvm.memcpy.", 0) == 0)
    return Intrinsic::MemCpy;
  if (name.rfind("llvm.memmove.", 0) == 0)
    return Intrinsic::MemMove;
  return Intrinsic::None;
}

// ---------------------------------------------------------------------------
// Module
// ---------------------------------------------------------------------------

Module::Module() {
  voidTy = types_.getVoid();
  i1Ty = types_.getInt(1);
  i8Ty = types_.getInt(8);
  i16Ty = types_.getInt(16);
  i32Ty = types_.getInt(32);
  i64Ty = types_.getInt(64);
}

Type *Module::intType(unsigned bits) {
  return types_.getInt(bits);
}

Type *Module::arrayType(Type *elem, uint64_t count) {
  return types_.getArray(elem, count);
}

Type *Module::functionType(Type *ret, std::vector<Type *> params, bool varArg) {
  return types_.getFunction(ret, std::move(params), varArg);
}

Constant *Module::getInt(Type *type, uint64_t value) {
  assert(type->isInt());
  if (type->bits < 64)
    value &= (uint64_t(1) << type->bits) - 1;
  auto key = std::make_pair(static_cast<const Type *>(type), value);
  auto it = intConstants_.find(key);
  if (it != intConstants_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantInt>());
  c->vkind = ValueKind::ConstantInt;
  c->type = type;
  c->value = value;
  intConstants_.emplace(key, c);
  return c;
}

Constant *Module::getZeroInit(Type *type) {
  auto it = zeroConstants_.find(type);
  if (it != zeroConstants_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantZero>());
  c->vkind = ValueKind::ConstantZero;
  c->type = type;
  zeroConstants_.emplace(type, c);
  return c;
}

Constant *Module::getNull(Type *ptrType) {
  auto key = nullConstants_.find(ptrType);
  if (key != nullConstants_.end())
    return key->second;
  auto *c = add(std::make_unique<ConstantNull>());
  c->vkind = ValueKind::ConstantNull;
  c->type = ptrType;
  nullConstants_.emplace(ptrType, c);
  return c;
}

Constant *Module::getGlobalOffset(Type *ptrType, GlobalVariable *global,
                                  int64_t offset) {
  // Interned by position and pointer type.  The index list is the one the
  // text uses: down the dimensions of an array object, in units of each
  // element; an offset inside an element has no such list, and the address
  // is written in bytes instead.
  std::vector<int64_t> indices;
  const Type *type = global->valueType;
  int64_t rest = offset;
  if (!type->isArray()) {
    const int64_t size = static_cast<int64_t>(typeSize(type));
    if (rest % size == 0)
      indices.push_back(rest / size);
  } else {
    indices.push_back(0);
    while (type->isArray()) {
      const int64_t size = static_cast<int64_t>(typeSize(type->elem));
      indices.push_back(rest / size);
      rest %= size;
      type = type->elem;
    }
    if (rest != 0)
      indices.clear();
  }
  const auto key = std::make_tuple(static_cast<const GlobalVariable *>(global),
                                   offset, static_cast<const Type *>(ptrType));
  auto it = globalOffsets_.find(key);
  if (it != globalOffsets_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantExpr>());
  c->vkind = ValueKind::ConstantExpr;
  c->type = ptrType;
  c->srcTy = global->valueType;
  c->global = global;
  c->indices = indices;
  c->offset = offset;
  globalOffsets_.emplace(key, c);
  return c;
}

Constant *Module::getUndef(Type *type) {
  auto it = undefConstants_.find(type);
  if (it != undefConstants_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantUndef>());
  c->vkind = ValueKind::ConstantUndef;
  c->type = type;
  undefConstants_.emplace(type, c);
  return c;
}

Constant *Module::getPoison(Type *type) {
  auto it = poisonConstants_.find(type);
  if (it != poisonConstants_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantPoison>());
  c->vkind = ValueKind::ConstantPoison;
  c->type = type;
  poisonConstants_.emplace(type, c);
  return c;
}

Constant *Module::getArray(Type *type, std::vector<Constant *> elems) {
  auto key =
      std::make_pair(static_cast<const Type *>(type),
                     std::vector<const Constant *>(elems.begin(), elems.end()));
  auto it = arrayConstants_.find(key);
  if (it != arrayConstants_.end())
    return it->second;
  auto *c = add(std::make_unique<ConstantArray>());
  c->vkind = ValueKind::ConstantArray;
  c->type = type;
  c->elems = std::move(elems);
  arrayConstants_.emplace(std::move(key), c);
  return c;
}

GlobalVariable *Module::createGlobal(const std::string &name, Type *valueType,
                                     Constant *init, bool isConstant,
                                     Linkage linkage) {
  auto *g = add(std::make_unique<GlobalVariable>());
  g->vkind = ValueKind::Global;
  g->type = types_.getPointer(valueType);
  g->name = name;
  g->valueType = valueType;
  g->init = init;
  g->isConstant = isConstant;
  g->linkage = linkage;
  globals.push_back(g);
  return g;
}

Function *Module::createFunction(Type *ret, std::vector<Type *> params,
                                 const std::string &name) {
  auto *fn = add(std::make_unique<Function>());
  fn->vkind = ValueKind::Function;
  fn->type = functionType(ret, std::move(params));
  fn->name = name;
  fn->isDeclaration = true;
  functions.push_back(fn);
  return fn;
}

Argument *Module::createArgument(Function *fn, Type *type,
                                 const std::string &name) {
  auto *arg = add(std::make_unique<Argument>());
  arg->vkind = ValueKind::Argument;
  arg->type = type;
  arg->name = name;
  fn->args.push_back(arg);
  return arg;
}

Block *Module::createBlock(Function *fn, const std::string &name) {
  auto *block = add(std::make_unique<Block>());
  block->vkind = ValueKind::Block;
  block->name = name;
  if (fn) {
    block->parent = fn;
    fn->blocks.push_back(block);
  }
  return block;
}

Instruction *Module::createInstruction(Opcode op, Type *type) {
  auto *inst = add(std::make_unique<Instruction>());
  inst->vkind = ValueKind::Instruction;
  inst->op = op;
  inst->type = type;
  return inst;
}

Instruction *Module::cloneInto(Instruction *src, Block *block) {
  Instruction *copy = createInstruction(src->op, src->type);
  copy->srcTy = src->srcTy;
  copy->pred = src->pred;
  copy->flags = src->flags;
  copy->align = src->align;
  copy->blocks = src->blocks;
  copy->initOperands(src->operands);
  block->insts.push_back(copy);
  copy->parent = block;
  return copy;
}

Function *Module::getFunction(const std::string &name) const {
  for (Function *fn : functions)
    if (fn->name == name)
      return fn;
  return nullptr;
}

GlobalVariable *Module::getGlobal(const std::string &name) const {
  for (GlobalVariable *g : globals)
    if (g->name == name)
      return g;
  return nullptr;
}

void Module::eraseInstruction(Instruction *inst) {
  if (inst->parent) {
    auto &insts = inst->parent->insts;
    insts.erase(std::find(insts.begin(), insts.end(), inst));
    inst->parent = nullptr;
  }
  inst->dropAllReferences();
}

void replaceAllUsesWith(Value *from, Value *to) {
  if (from == to)
    return;
  std::vector<Use> uses;
  uses.swap(from->uses);
  for (const Use &use : uses) {
    // Entries of instructions that were removed in the meantime are stale.
    if (!use.user->isLive() || use.user->operands[use.index] != from)
      continue;
    use.user->setOperand(use.index, to);
  }
}

// ---------------------------------------------------------------------------
// Textual output
// ---------------------------------------------------------------------------

namespace {

std::string quoted(const std::string &text) {
  std::string out = "\"";
  for (unsigned char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += static_cast<char>(c);
    } else if (c < 0x20 || c >= 0x7f) {
      out += '\\';
      out += "0123456789ABCDEF"[c >> 4];
      out += "0123456789ABCDEF"[c & 15];
    } else {
      out += static_cast<char>(c);
    }
  }
  return out + "\"";
}

std::string localRef(const Value *v) {
  return v->name.empty() ? std::to_string(v->id) : v->name;
}

bool needsQuotes(const std::string &name) {
  for (char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '$' ||
          c == '-'))
      return true;
  return false;
}

// The address of a constant position inside a global, as a getelementptr
// expression whose result type is the constant's own pointer type.
std::string constantGepText(const ConstantExpr *expr) {
  const Type *object = expr->global->valueType;
  const Type *pointee = expr->type->elem; // null for an opaque pointer
  const int64_t offset = expr->offset;
  // "inbounds" states that the address lies inside the object.
  const bool inBounds =
      offset >= 0 && offset <= static_cast<int64_t>(typeSize(object));
  const std::string head =
      std::string("getelementptr ") + (inBounds ? "inbounds (" : "(");
  const std::string name = valueName(expr->global);
  // "<src> <pointer to src> @g" with the indices from `from` on.
  auto withIndices = [&](const Type *src, size_t from) {
    std::string text = head + typeName(src) + ", ";
    text += pointee ? typeName(src) + "*" : typeName(expr->type);
    text += " " + name;
    for (size_t i = from; i < expr->indices.size(); ++i)
      text += ", i32 " + std::to_string(expr->indices[i]);
    return text + ")";
  };

  if (!expr->indices.empty()) {
    // The type the indices lead to.
    const Type *reached = object;
    for (size_t i = 1; i < expr->indices.size() && reached->isArray(); ++i)
      reached = reached->elem;
    if (!pointee || pointee == reached) {
      // With opaque pointers the leading index of an array object is
      // implied by naming the element type as the source.
      if (!pointee && object->isArray())
        return withIndices(object->elem, 1);
      return withIndices(object, 0);
    }
  }
  // In bytes: the object is viewed as an array of the result's element
  // type, or of i8 where the offset falls inside an element.
  if (!pointee)
    return head + "i8, " + typeName(expr->type) + " " + name + ", i32 " +
           std::to_string(offset) + ")";
  const int64_t size = static_cast<int64_t>(typeSize(pointee));
  const std::string view = "bitcast (" + typeName(object) + "* " + name +
                           " to " + typeName(pointee) + "*)";
  if (offset % size == 0)
    return head + typeName(pointee) + ", " + typeName(pointee) + "* " + view +
           ", i32 " + std::to_string(offset / size) + ")";
  const std::string bytes = "i8* getelementptr (i8, i8* bitcast (" +
                            typeName(object) + "* " + name + " to i8*), i32 " +
                            std::to_string(offset) + ")";
  return "bitcast (" + bytes + " to " + typeName(expr->type) + ")";
}

std::string constantText(const Constant *c) {
  switch (c->vkind) {
  case ValueKind::ConstantInt:
    return std::to_string(static_cast<const ConstantInt *>(c)->sval());
  case ValueKind::ConstantNull:
    return "null";
  case ValueKind::ConstantUndef:
    return "undef";
  case ValueKind::ConstantPoison:
    return "poison";
  case ValueKind::ConstantZero:
    return "zeroinitializer";
  case ValueKind::ConstantArray: {
    std::string text = "[";
    const auto &elems = static_cast<const ConstantArray *>(c)->elems;
    for (size_t i = 0; i < elems.size(); ++i) {
      if (i)
        text += ", ";
      text += valueText(elems[i]);
    }
    return text + "]";
  }
  case ValueKind::ConstantExpr:
    return constantGepText(static_cast<const ConstantExpr *>(c));
  default:
    return "<constant>";
  }
}

// True when the instruction defines a value that the text refers to.
bool hasResult(const Instruction *inst) {
  if (isVoidOp(inst->op))
    return false;
  return !(inst->op == Opcode::Call && inst->type->isVoid());
}

std::string typeList(const std::vector<Type *> &types) {
  std::string text;
  for (size_t i = 0; i < types.size(); ++i) {
    if (i)
      text += ", ";
    text += typeName(types[i]);
  }
  return text;
}

} // namespace

std::string valueName(const Value *v) {
  std::string prefix =
      (v->vkind == ValueKind::Global || v->vkind == ValueKind::Function) ? "@"
                                                                         : "%";
  if (v->name.empty())
    return prefix + std::to_string(v->id);
  if (needsQuotes(v->name))
    return prefix + quoted(v->name);
  return prefix + v->name;
}

std::string valueText(const Value *v) {
  if (!v->isConstant())
    return valueName(v);
  return typeName(v->type) + " " +
         constantText(static_cast<const Constant *>(v));
}

std::string instructionText(const Instruction *inst) {
  std::string text;
  if (hasResult(inst))
    text += valueName(inst) + " = ";

  // An operand without its type: the number of a constant, or %x / @x.
  auto ref = [&](unsigned i) {
    const Value *v = inst->operands[i];
    if (v->isConstant())
      return constantText(static_cast<const Constant *>(v));
    return valueName(v);
  };
  // "<type> <operand>".
  auto typed = [&](unsigned i) {
    const Value *v = inst->operands[i];
    // A function is a value only as a pointer to it.
    if (v->vkind == ValueKind::Function)
      return typeName(v->type) + "* " + ref(i);
    return typeName(v->type) + " " + ref(i);
  };
  // "<type> <operand>" for each operand from `from`, comma separated.
  auto typedList = [&](unsigned from) {
    std::string list;
    for (unsigned i = from; i < inst->operands.size(); ++i) {
      if (i != from)
        list += ", ";
      list += typed(i);
    }
    return list;
  };

  switch (inst->op) {
  case Opcode::Ret:
    if (!inst->operands.empty())
      text += "ret " + typed(0);
    else
      text += "ret void";
    break;
  case Opcode::Br:
    text += "br label " + valueName(inst->blocks[0]);
    break;
  case Opcode::CondBr:
    text += "br i1 " + ref(0) + ", label " + valueName(inst->blocks[0]) +
            ", label " + valueName(inst->blocks[1]);
    break;
  case Opcode::Switch:
    text +=
        "switch " + typed(0) + ", label " + valueName(inst->blocks[0]) + " [";
    for (size_t i = 1; i < inst->blocks.size(); ++i)
      text += " " + typeName(inst->operands[i]->type) + " " + ref(i) +
              ", label " + valueName(inst->blocks[i]);
    text += " ]";
    break;
  case Opcode::Unreachable:
    text += "unreachable";
    break;
  case Opcode::Alloca:
    text += std::string("alloca ") + typeName(inst->srcTy);
    break;
  case Opcode::Load:
    text += "load " + typeName(inst->type) + ", " + typed(0);
    break;
  case Opcode::Store:
    text += "store " + typed(0) + ", " + typed(1);
    break;
  case Opcode::GetElementPtr:
    text += "getelementptr";
    if (inst->hasFlag(FlagInbounds))
      text += " inbounds";
    text += std::string(" ") + typeName(inst->srcTy) + ", " + typed(0);
    for (unsigned i = 1; i < inst->operands.size(); ++i)
      text += ", " + typed(i);
    break;
  case Opcode::ICmp:
    text += std::string("icmp ") + predName(inst->pred) + " " +
            typeName(inst->operands[0]->type) + " " + ref(0) + ", " + ref(1);
    break;
  case Opcode::Call:
    // The return type is part of the syntax even for a void call.
    text += std::string("call ") + typeName(inst->type) + " " +
            valueName(inst->operands[0]) + "(" + typedList(1) + ")";
    break;
  case Opcode::Phi:
    text += "phi " + typeName(inst->type);
    for (size_t i = 0; i < inst->operands.size(); ++i)
      text += (i ? ", [ " : " [ ") + ref(i) + ", " +
              valueName(inst->blocks[i]) + " ]";
    break;
  case Opcode::Select:
    text += "select i1 " + ref(0) + ", " + typed(1) + ", " + typed(2);
    break;
  default:
    if (inst->isBinaryOp()) {
      text += opcodeName(inst->op);
      if (inst->hasFlag(FlagNSW))
        text += " nsw";
      if (inst->hasFlag(FlagNUW))
        text += " nuw";
      if (inst->hasFlag(FlagExact))
        text += " exact";
      text += " " + typeName(inst->operands[0]->type) + " " + ref(0) + ", " +
              ref(1);
    } else if (inst->isCast()) {
      text += std::string(opcodeName(inst->op)) + " " + typed(0) + " to " +
              typeName(inst->type);
    } else {
      text += opcodeName(inst->op);
    }
    break;
  }
  if (inst->align)
    text += ", align " + std::to_string(inst->align);
  return text;
}

void renumberUnnamed(Function *fn) {
  unsigned counter = 0;
  for (Argument *arg : fn->args)
    if (arg->name.empty())
      arg->id = counter++;

  // Unnamed blocks take numbers too, in their place of the sequence.
  for (Block *block : fn->blocks) {
    if (block->name.empty())
      block->id = counter++;
    for (Instruction *inst : block->insts)
      if (inst->name.empty() && hasResult(inst))
        inst->id = counter++;
  }
}

void printModule(const Module &module, std::ostream &out) {
  if (!module.sourceFilename.empty()) {
    out << "; ModuleID = '" << module.sourceFilename << "'\n";
    out << "source_filename = " << quoted(module.sourceFilename) << "\n\n";
  }

  for (const GlobalVariable *g : module.globals) {
    out << valueName(g) << " = ";
    if (g->isDeclaration()) {
      out << "external global " << typeName(g->valueType) << "\n";
      continue;
    }
    if (g->linkage == Linkage::Internal)
      out << "internal ";
    else if (g->linkage == Linkage::Private)
      out << "private ";
    out << (g->isConstant ? "constant " : "global ") << typeName(g->valueType)
        << " " << constantText(g->init) << "\n";
  }
  if (!module.globals.empty())
    out << "\n";

  for (const Function *fn : module.functions) {
    out << (fn->isDeclaration ? "declare " : "define ");
    if (!fn->isDeclaration && fn->linkage == Linkage::Internal)
      out << "internal ";
    out << typeName(fn->type->ret) << " " << valueName(fn) << "(";
    // A declaration has no Argument objects; the parameter types come from
    // the function type either way.
    for (size_t i = 0; i < fn->type->params.size(); ++i) {
      if (i)
        out << ", ";
      out << typeName(fn->type->params[i]);
      if (!fn->isDeclaration)
        out << " " << valueName(fn->args[i]);
    }
    if (fn->type->varArg)
      out << (fn->type->params.empty() ? "..." : ", ...");
    out << ")";
    if (fn->isDeclaration) {
      out << "\n\n";
      continue;
    }
    out << " {\n";
    for (const Block *block : fn->blocks) {
      // An unnamed block is referred to by its number.
      if (block->name.empty())
        out << block->id << ":\n";
      else
        out << block->name << ":\n";
      for (const Instruction *inst : block->insts)
        out << "  " << instructionText(inst) << "\n";
    }
    out << "}\n";
  }
}

// ---------------------------------------------------------------------------
// Control-flow graph helpers
// ---------------------------------------------------------------------------

namespace {

// Depth-first postorder walk over the successor edges of the terminators.
void collectPostorder(Block *entry, std::set<Block *> &visited,
                      std::vector<Block *> &order) {
  std::vector<std::pair<Block *, size_t>> stack;
  visited.insert(entry);
  stack.emplace_back(entry, 0);
  while (!stack.empty()) {
    Block *block = stack.back().first;
    Instruction *term = block->terminator();
    if (term && stack.back().second < term->blocks.size()) {
      Block *succ = term->blocks[stack.back().second++];
      if (visited.insert(succ).second)
        stack.emplace_back(succ, 0);
    } else {
      order.push_back(block);
      stack.pop_back();
    }
  }
}

} // namespace

std::vector<Block *> reachableBlocks(Function *fn) {
  std::set<Block *> visited;
  std::vector<Block *> order;
  if (!fn->blocks.empty())
    collectPostorder(fn->entry(), visited, order);
  std::reverse(order.begin(), order.end());
  return order;
}

void removeUnreachableBlocks(Function *fn) {
  std::set<Block *> live;
  for (Block *block : reachableBlocks(fn))
    live.insert(block);
  for (auto it = fn->blocks.begin(); it != fn->blocks.end();) {
    if (live.count(*it)) {
      ++it;
      continue;
    }
    for (Instruction *inst : (*it)->insts) {
      inst->dropAllReferences();
      inst->parent = nullptr;
    }
    (*it)->insts.clear();
    it = fn->blocks.erase(it);
  }
}

// ---------------------------------------------------------------------------
// Constant folding
// ---------------------------------------------------------------------------

namespace {

// Arithmetic on the low `bits` bits, wrapping around as the IR requires.
uint64_t maskTo(uint64_t value, unsigned bits) {
  return bits >= 64 ? value : value & ((uint64_t(1) << bits) - 1);
}

} // namespace

Constant *foldBinOp(Module &module, Opcode op, const ConstantInt *lhs,
                    const ConstantInt *rhs) {
  const unsigned bits = lhs->type->bits;
  if (bits == 0 || bits > 64 || rhs->type->bits != bits)
    return nullptr;
  const uint64_t a = lhs->value;
  const uint64_t b = rhs->value;
  const int64_t sa = lhs->sval();
  const int64_t sb = rhs->sval();
  uint64_t result = 0;

  switch (op) {
  case Opcode::Add:
    result = a + b;
    break;
  case Opcode::Sub:
    result = a - b;
    break;
  case Opcode::Mul:
    result = a * b;
    break;
  case Opcode::SDiv:
    if (b == 0)
      return nullptr;
    result = sb == -1 ? uint64_t(-sa) : uint64_t(sa / sb);
    break;
  case Opcode::SRem:
    if (b == 0)
      return nullptr;
    result = sb == -1 ? 0 : uint64_t(sa % sb);
    break;
  case Opcode::UDiv:
    if (b == 0)
      return nullptr;
    result = a / b;
    break;
  case Opcode::URem:
    if (b == 0)
      return nullptr;
    result = a % b;
    break;
  case Opcode::And:
    result = a & b;
    break;
  case Opcode::Or:
    result = a | b;
    break;
  case Opcode::Xor:
    result = a ^ b;
    break;
  case Opcode::Shl:
    if (b >= bits)
      return nullptr; // poison
    result = a << b;
    break;
  case Opcode::LShr:
    if (b >= bits)
      return nullptr;
    result = a >> b;
    break;
  case Opcode::AShr:
    if (b >= bits)
      return nullptr;
    result = b == 0 ? a : maskTo(uint64_t(sa >> (b - 1)) >> 1, bits);
    break;
  default:
    return nullptr;
  }
  return module.getInt(lhs->type, maskTo(result, bits));
}

Constant *foldICmp(Module &module, CmpPred pred, const ConstantInt *lhs,
                   const ConstantInt *rhs) {
  if (lhs->type != rhs->type)
    return nullptr;
  const int64_t a = lhs->sval();
  const int64_t b = rhs->sval();
  const uint64_t ua = lhs->value;
  const uint64_t ub = rhs->value;
  bool result = false;
  switch (pred) {
  case CmpPred::EQ:
    result = ua == ub;
    break;
  case CmpPred::NE:
    result = ua != ub;
    break;
  case CmpPred::SGT:
    result = a > b;
    break;
  case CmpPred::SGE:
    result = a >= b;
    break;
  case CmpPred::SLT:
    result = a < b;
    break;
  case CmpPred::SLE:
    result = a <= b;
    break;
  case CmpPred::UGT:
    result = ua > ub;
    break;
  case CmpPred::UGE:
    result = ua >= ub;
    break;
  case CmpPred::ULT:
    result = ua < ub;
    break;
  case CmpPred::ULE:
    result = ua <= ub;
    break;
  }
  return module.getInt(module.i1Ty, result ? 1 : 0);
}

Constant *foldCast(Module &module, Opcode op, const ConstantInt *value,
                   Type *type) {
  if (!type->isInt())
    return nullptr;
  const unsigned from = value->type->bits;
  const unsigned to = type->bits;
  uint64_t result = value->value;
  switch (op) {
  case Opcode::ZExt:
    break;
  case Opcode::SExt:
    result = static_cast<uint64_t>(value->sval());
    break;
  case Opcode::Trunc:
    break;
  default:
    return nullptr;
  }
  return module.getInt(type, maskTo(result, to));
}

} // namespace ir

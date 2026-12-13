#include "frontend/SysYTypes.h"

namespace sysy {

namespace {

Type *findOrCreate(std::vector<std::unique_ptr<Type>> &owned,
                   const Type &proto) {
  for (const auto &t : owned)
    if (t->kind == proto.kind && t->elem == proto.elem &&
        t->count == proto.count && t->ret == proto.ret &&
        t->params == proto.params)
      return t.get();
  owned.push_back(std::make_unique<Type>(proto));
  return owned.back().get();
}

} // namespace

int64_t Type::elementCount() const {
  int64_t count = 1;
  for (const Type *t = this; t->isArray(); t = t->elem) {
    if (t->count < 0)
      return -1;
    count *= t->count;
  }
  return count;
}

std::vector<int> arrayDims(const Type *type) {
  std::vector<int> dims;
  const Type *t = type;
  if (t->isPointer())
    t = t->elem;
  for (; t->isArray(); t = t->elem)
    dims.push_back(t->count);
  return dims;
}

std::vector<int> indexDims(const Type *type) {
  if (!type->isPointer())
    return arrayDims(type);
  // The first subscript consumes the pointer; its "dimension" is never a
  // multiplier, so a placeholder of 1 is enough.
  std::vector<int> dims{1};
  for (const Type *t = type->elem; t->isArray(); t = t->elem)
    dims.push_back(t->count);
  return dims;
}

Type *indexedType(Type *type) {
  if (type->isArray())
    return type->elem;
  // A pointer to an array loses one dimension, a pointer to int yields int.
  return type->elem;
}

std::string typeName(const Type *type) {
  switch (type->kind) {
  case TypeKind::Int:
    return "int";
  case TypeKind::Void:
    return "void";
  case TypeKind::Array:
    return typeName(type->elem) + "[" + std::to_string(type->count) + "]";
  case TypeKind::Pointer:
    return typeName(type->elem) + "[]";
  case TypeKind::Function: {
    std::string text = typeName(type->ret) + " (";
    for (size_t i = 0; i < type->params.size(); ++i) {
      if (i)
        text += ", ";
      text += typeName(type->params[i]);
    }
    return text + ")";
  }
  }
  return "<type>";
}

TypeTable::TypeTable() {
  Type intProto{};
  intProto.kind = TypeKind::Int;
  intTy = findOrCreate(owned_, intProto);
  Type voidProto{};
  voidProto.kind = TypeKind::Void;
  voidTy = findOrCreate(owned_, voidProto);
}

Type *TypeTable::array(Type *elem, int count) {
  Type proto{};
  proto.kind = TypeKind::Array;
  proto.elem = elem;
  proto.count = count;
  return findOrCreate(owned_, proto);
}

Type *TypeTable::pointer(Type *pointee) {
  Type proto{};
  proto.kind = TypeKind::Pointer;
  proto.elem = pointee;
  return findOrCreate(owned_, proto);
}

Type *TypeTable::function(Type *ret, std::vector<Type *> params) {
  Type proto{};
  proto.kind = TypeKind::Function;
  proto.ret = ret;
  proto.params = std::move(params);
  return findOrCreate(owned_, proto);
}

Type *TypeTable::arrayWithDims(const std::vector<int> &dims) {
  Type *type = intTy;
  for (auto it = dims.rbegin(); it != dims.rend(); ++it)
    type = array(type, *it);
  return type;
}

} // namespace sysy

// The SysY type system.
//
// SysY has int, void (function return types only), arrays of int, and
// pointers to arrays for array parameters.  Types are created through a
// TypeTable, which owns them and gives equal types the same object.

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace sysy {

enum class TypeKind { Int, Void, Array, Pointer, Function };

struct Type {
  TypeKind kind;
  Type *elem = nullptr;       // Array: element type; Pointer: pointee type
  int count = 0;              // Array: number of elements (-1: unknown)
  Type *ret = nullptr;        // Function: return type
  std::vector<Type *> params; // Function: parameter types

  bool isInt() const { return kind == TypeKind::Int; }
  bool isVoid() const { return kind == TypeKind::Void; }
  bool isArray() const { return kind == TypeKind::Array; }
  bool isPointer() const { return kind == TypeKind::Pointer; }
  bool isFunction() const { return kind == TypeKind::Function; }

  // Number of int elements of an array type with fully known dimensions.
  int64_t elementCount() const;
};

// The dimensions of an array or array-parameter type, outermost first.  For a
// pointer parameter the first dimension is already gone.
std::vector<int> arrayDims(const Type *type);

// The dimensions that subscripts walk over, outermost first, used for address
// arithmetic: `a[i0]...[ik]` sits at the flat offset
//   i0 * d1*...*dk + i1 * d2*...*dk + ...
// For an array this is arrayDims.  For a pointer parameter the first
// subscript consumes the pointer itself, so the list is a placeholder
// followed by the dimensions of the pointee.
std::vector<int> indexDims(const Type *type);

// The type of `a[i]`: one dimension is peeled off.
Type *indexedType(Type *type);

std::string typeName(const Type *type);

class TypeTable {
public:
  TypeTable();
  Type *intTy;
  Type *voidTy;

  Type *array(Type *elem, int count);
  Type *pointer(Type *pointee);
  Type *function(Type *ret, std::vector<Type *> params);
  // int[dims[0]][dims[1]]...; dims are given outermost first.
  Type *arrayWithDims(const std::vector<int> &dims);

private:
  std::vector<std::unique_ptr<Type>> owned_;
};

} // namespace sysy

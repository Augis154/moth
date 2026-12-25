#ifndef TYPES_H
#define TYPES_H

#include "common.h"
#include "compiler.h"
#include "lib/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TYPES_BUILTIN(X)                       \
  X(TYPE_KIND_ERROR, 0, error)                 \
                                               \
  X(TYPE_KIND_U8, 1, u8)                       \
  X(TYPE_KIND_U16, 2, u16)                     \
  X(TYPE_KIND_U32, 4, u32)                     \
  X(TYPE_KIND_U64, 8, u64)                     \
  X(TYPE_KIND_I8, 1, i8)                       \
  X(TYPE_KIND_I16, 2, i16)                     \
  X(TYPE_KIND_I32, 4, i32)                     \
  X(TYPE_KIND_I64, 8, i64)                     \
  X(TYPE_KIND_BOOL, 1, bool)                   \
                                               \
  X(TYPE_KIND_F32, 4, f32)                     \
  X(TYPE_KIND_F64, 8, f64)                     \
                                               \
  X(TYPE_KIND_UNTYPED_INT, 8, untyped_int)     \
  X(TYPE_KIND_UNTYPED_FLOAT, 8, untyped_float) \
  X(TYPE_KIND_NULL, 8, null)                   \
                                               \
  X(TYPE_KIND_VOID, 0, void)                   \
  X(TYPE_KIND_UNDEF, 0, undef)

typedef enum {
#define TYPE_ENUM(kind, size, ident) kind,
  TYPES_BUILTIN(TYPE_ENUM)
#undef TYPE_ENUM

  // Kinds built from other types
  TYPE_KIND_POINTER,
  TYPE_KIND_RAW_POINTER,
  TYPE_KIND_ARRAY,
  TYPE_KIND_SLICE,
  TYPE_KIND_STRUCT,
  TYPE_KIND_FUNCTION,
} TypeKind;

typedef struct {
  Type *base_type;
} TypePointer;

typedef struct {
  Type *elem_type;
  uint32_t length;
} TypeArray;

// A field of a type: its name, its type and where it is in memory
typedef struct {
  const char *name;
  Type *type;
  uint32_t offset;
  AstExpr *default_value; // NULL when it has none
} TypeField;

typedef struct {
  TypeField *fields;
  uint32_t field_count;
  Symbol *symbol; // The struct's declaration, which resolves its layout; NULL for a slice
} TypeStruct;

typedef struct {
  Type *return_type;
  Type **param_types;

  uint32_t param_count;
  uint32_t required_count;
  bool is_variadic;
} TypeFunction;

struct Type_ {
  TypeKind kind;
  uint32_t size;      // Read with `type_size`: 0 for an array, and for a struct whose layout is not resolved yet
  uint32_t alignment; // Read with `type_alignment`
  const char *name;

  union {
    TypePointer pointer;
    TypeArray array;
    TypeStruct structure; // A struct, or a slice
    TypeFunction function;
  };
};

// A slice is `{ptr, len}`: its first two fields, in the `structure` of the slice type
#define SLICE_PTR_INDEX 0
#define SLICE_LEN_INDEX 1

#define SLICE_FIELD(slice, index) ((slice)->structure.fields[(index)])

#define SLICE_PTR_FIELD(slice) SLICE_FIELD(slice, SLICE_PTR_INDEX)
#define SLICE_LEN_FIELD(slice) SLICE_FIELD(slice, SLICE_LEN_INDEX)

#define SLICE_PTR_TYPE(slice) (SLICE_PTR_FIELD(slice).type)
#define SLICE_ELEM_TYPE(slice) (SLICE_PTR_TYPE(slice)->pointer.base_type)

#define TYPE_EXTERN(kind, size, ident) extern Type *const type_##ident;
TYPES_BUILTIN(TYPE_EXTERN)
#undef TYPE_EXTERN

extern Type *const type_void_ptr;

// What kind a type is
bool type_is_void(Type *type);
bool type_is_bool(Type *type);
bool type_is_integer(Type *type);
bool type_is_signed_integer(Type *type);
bool type_is_unsigned_integer(Type *type);
bool type_is_float(Type *type);
bool type_is_numeric(Type *type);
bool type_is_pointer(Type *type);
bool type_is_raw_pointer(Type *type);
bool type_is_any_pointer(Type *type);
bool type_is_array(Type *type);
bool type_is_slice(Type *type);
bool type_is_struct(Type *type);
// An array, a slice or a raw pointer to sized elements: something that can be indexed and sliced
bool type_is_indexable(Type *type);
// A struct or a slice: something with named fields
bool type_has_fields(Type *type);
// Values that are handled by the address of their storage instead of being loaded into a register
bool type_is_aggregate(Type *type);

// Compiler-internal types
bool type_is_untyped(Type *type);
bool type_is_internal(Type *type);

// Properties

// The size and alignment in bytes; the layout of a struct has to be resolved first
uint32_t type_size(const Type *type);
uint32_t type_alignment(const Type *type);

// Whether the size is known: false for a struct whose layout is not resolved yet, and for an array of them
bool type_is_complete(const Type *type);

// Whether a value of the type can be stored; its layout does not have to be resolved
bool type_has_storage(Type *type);
// Whether methods can be declared on `type`: structs and the builtin scalar types
bool type_can_have_methods(Type *type);
// Whether the integer with the given sign and magnitude is representable in the integer type `type`
bool type_int_fits(Type *type, bool negative, uint64_t magnitude);
// How diagnostics spell the type; internal types read as what they are (`integer literal`), not their identifier
const char *type_display_name(Type *type);

// Which operators a type supports
bool type_is_comparable(Type *type);
bool type_is_orderable(Type *type);

// Relations between types
// Same type; the error type equals every type, so that an error is reported once
bool type_equals(Type *a, Type *b);
// Whether a value of `from_type` converts implicitly to `to_type`
bool type_can_widen_to(Type *from_type, Type *to_type);
// The type both operands convert to, or NULL when they have none
Type *type_common(Type *a, Type *b);

// Building and deriving types; building the same type again gives the same `Type`
// Builds the type `*base`
Type *type_pointer_to(CompilationUnit *comp_unit, Type *base_type);
// Builds the type `[*]base`
Type *type_raw_pointer_to(CompilationUnit *comp_unit, Type *base_type);
// Builds the type `[length]element`
Type *type_array_of(CompilationUnit *comp_unit, Type *elem_type, uint32_t length);
// Builds the type `[]element`
Type *type_slice_of(CompilationUnit *comp_unit, Type *elem_type);
// The element type of an array, a slice or a raw pointer
Type *type_elem(Type *type);
// The concrete type an untyped literal takes when nothing else decides it
Type *type_default(Type *type);

// Fields of a type
// Finds the field `name` of `type`, a struct or a slice; false when it has none.
bool type_find_field(Type *type, const char *name, TypeField *field);

#endif // TYPES_H
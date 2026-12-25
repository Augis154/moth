#include "types.h"
#include "common.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Builtin types

// A builtin is aligned to its size; one without storage gets 1, so that aligning to it is always valid.
#define TYPE_DEFINE(type_kind, bytes, ident)                                                   \
  static Type type_##ident##_def = {                                                           \
    .kind = type_kind, .size = bytes, .alignment = (bytes) > 0 ? (bytes) : 1, .name = #ident};
TYPES_BUILTIN(TYPE_DEFINE)
#undef TYPE_DEFINE

#define TYPE_PTRS(kind, size, ident) Type *const type_##ident = &type_##ident##_def;
TYPES_BUILTIN(TYPE_PTRS)
#undef TYPE_PTRS

static Type type_void_ptr_def = {
  .kind = TYPE_KIND_POINTER,
  .size = 8,
  .alignment = 8,
  .name = "*void",
  .pointer = {.base_type = &type_void_def},
};
Type *const type_void_ptr = &type_void_ptr_def;

// What kind a type is

bool type_is_void(Type *type) {
  return type == type_void;
}

bool type_is_bool(Type *type) {
  return type == type_bool || type == type_error;
}

bool type_is_integer(Type *type) {
  return type_is_unsigned_integer(type) || type_is_signed_integer(type);
}

bool type_is_signed_integer(Type *type) {
  return type == type_error || type == type_i8 || type == type_i16 || type == type_i32 || type == type_i64 ||
         type == type_untyped_int;
}

bool type_is_unsigned_integer(Type *type) {
  return type == type_error || type == type_u8 || type == type_u16 || type == type_u32 || type == type_u64 ||
         type == type_untyped_int;
}

bool type_is_float(Type *type) {
  return type == type_error || type == type_f64 || type == type_f32 || type == type_untyped_float;
}

bool type_is_numeric(Type *type) {
  return type_is_integer(type) || type_is_float(type);
}

bool type_is_pointer(Type *type) {
  if (!type) return false;
  return type->kind == TYPE_KIND_POINTER;
}

bool type_is_raw_pointer(Type *type) {
  if (!type) return false;
  return type->kind == TYPE_KIND_RAW_POINTER;
}

bool type_is_any_pointer(Type *type) {
  return type_is_pointer(type) || type_is_raw_pointer(type);
}

bool type_is_array(Type *type) {
  if (!type) return false;
  return type->kind == TYPE_KIND_ARRAY;
}

bool type_is_slice(Type *type) {
  if (!type) return false;
  return type->kind == TYPE_KIND_SLICE;
}

bool type_is_struct(Type *type) {
  if (!type) return false;
  return type->kind == TYPE_KIND_STRUCT;
}

bool type_is_indexable(Type *type) {
  if (type_is_raw_pointer(type)) return type_has_storage(type->pointer.base_type);
  return type_is_array(type) || type_is_slice(type);
}

bool type_has_fields(Type *type) {
  return type_is_struct(type) || type_is_slice(type);
}

bool type_is_aggregate(Type *type) {
  return type_is_array(type) || type_is_slice(type) || type_is_struct(type);
}

// Compiler-internal types

bool type_is_untyped(Type *type) {
  return type == type_untyped_int || type == type_untyped_float || type == type_null || type == type_undef;
}

bool type_is_internal(Type *type) {
  return type == type_error || type_is_untyped(type);
}

// Properties

uint32_t type_size(const Type *type) {
  assert(type_is_complete(type) && "type_size: the layout of the type is not resolved");

  if (type->kind != TYPE_KIND_ARRAY) return type->size;

  // An array that is too large is reported by sema, so its size must not wrap around to a valid one
  uint64_t size = (uint64_t)type_size(type->array.elem_type) * type->array.length;
  return size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;
}

uint32_t type_alignment(const Type *type) {
  assert(type_is_complete(type) && "type_alignment: the layout of the type is not resolved");

  if (type->kind == TYPE_KIND_ARRAY) return type_alignment(type->array.elem_type);
  return type->alignment;
}

bool type_is_complete(const Type *type) {
  if (type->kind == TYPE_KIND_ARRAY) return type_is_complete(type->array.elem_type);
  return type->kind != TYPE_KIND_STRUCT || type->size > 0;
}

bool type_has_storage(Type *type) {
  return type && type != type_void && type != type_undef && type->kind != TYPE_KIND_FUNCTION;
}

bool type_can_have_methods(Type *type) {
  return type_is_struct(type) || ((type_is_numeric(type) || type_is_bool(type)) && !type_is_internal(type));
}

const char *type_display_name(Type *type) {
  if (type->kind == TYPE_KIND_UNTYPED_INT) return "integer literal";
  if (type->kind == TYPE_KIND_UNTYPED_FLOAT) return "float literal";

  return type->name;
}

bool type_int_fits(Type *type, bool negative, uint64_t magnitude) {
  switch (type->kind) {
  case TYPE_KIND_U8:
    return !negative && magnitude <= UINT8_MAX;
  case TYPE_KIND_U16:
    return !negative && magnitude <= UINT16_MAX;
  case TYPE_KIND_U32:
    return !negative && magnitude <= UINT32_MAX;
  case TYPE_KIND_U64:
    return !negative;

  // A signed type holds one more negative magnitude than positive
  case TYPE_KIND_I8:
    return magnitude <= (negative ? (uint64_t)INT8_MAX + 1 : (uint64_t)INT8_MAX);
  case TYPE_KIND_I16:
    return magnitude <= (negative ? (uint64_t)INT16_MAX + 1 : (uint64_t)INT16_MAX);
  case TYPE_KIND_I32:
    return magnitude <= (negative ? (uint64_t)INT32_MAX + 1 : (uint64_t)INT32_MAX);
  case TYPE_KIND_I64:
    return magnitude <= (negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX);

  case TYPE_KIND_BOOL:
    return !negative && magnitude <= 1;

  case TYPE_KIND_F32:
  case TYPE_KIND_F64:
  case TYPE_KIND_UNTYPED_INT:
  case TYPE_KIND_UNTYPED_FLOAT:
  case TYPE_KIND_NULL:
  case TYPE_KIND_POINTER:
  case TYPE_KIND_RAW_POINTER:
  case TYPE_KIND_ARRAY:
  case TYPE_KIND_SLICE:
  case TYPE_KIND_STRUCT:
  case TYPE_KIND_ERROR:
  case TYPE_KIND_VOID:
  case TYPE_KIND_UNDEF:
  case TYPE_KIND_FUNCTION:
    return false;
  }

  UNREACHABLE("type_int_fits: unhandled type kind");
}

// Which operators a type supports

bool type_is_comparable(Type *type) {
  return type_is_numeric(type) || type_is_bool(type) || type_is_any_pointer(type) || type == type_null;
}

bool type_is_orderable(Type *type) {
  return type_is_numeric(type) || type_is_raw_pointer(type);
}

// Relations between types

bool type_equals(Type *a, Type *b) {
  return a == b || a == type_error || b == type_error;
}

// Implicit conversions. They keep every value, except that an integer may be rounded when it becomes a float.
bool type_can_widen_to(Type *from_type, Type *to_type) {
  if (!from_type || !to_type) return false;
  if (type_equals(from_type, to_type)) return true;

  if (from_type == type_null) return type_is_any_pointer(to_type);
  if (to_type == type_null) return false;

  if (to_type == type_untyped_int) return false;
  if (to_type == type_untyped_float) return from_type == type_untyped_int;

  if (from_type == type_untyped_int) return type_is_integer(to_type) || type_is_float(to_type);
  if (from_type == type_untyped_float) return type_is_float(to_type);

  if (type_is_integer(from_type) && type_is_integer(to_type)) {
    if (type_is_signed_integer(from_type)) return type_is_signed_integer(to_type) && to_type->size >= from_type->size;
    return type_is_unsigned_integer(to_type) ? to_type->size >= from_type->size : to_type->size > from_type->size;
  }

  // An integer or a float converts to a float at least as wide
  if (type_is_numeric(from_type) && type_is_float(to_type)) {
    return to_type->size >= from_type->size;
  }

  // Any pointer converts implicitly to `*void`; the way back needs an explicit cast.
  if (type_is_any_pointer(from_type) && type_is_any_pointer(to_type)) {
    return type_is_void(to_type->pointer.base_type);
  }

  // An array converts to a `[*]T` pointer to its elements (or to `*void`); it is already represented by its address.
  if (type_is_array(from_type) && type_is_any_pointer(to_type)) {
    if (type_is_void(to_type->pointer.base_type)) return true;
    return type_is_raw_pointer(to_type) && type_equals(from_type->array.elem_type, to_type->pointer.base_type);
  }

  if (type_is_array(from_type) && type_is_slice(to_type)) {
    return type_equals(from_type->array.elem_type, type_elem(to_type));
  }

  return false;
}

Type *type_common(Type *a, Type *b) {
  if (a == b) return a;

  if (type_is_any_pointer(a) && type_is_any_pointer(b)) {
    if (type_can_widen_to(a, b)) return b;
    if (type_can_widen_to(b, a)) return a;
    return NULL;
  }

  if (a == type_null && type_is_any_pointer(b)) return b;
  if (b == type_null && type_is_any_pointer(a)) return a;

  if (!type_is_numeric(a) || !type_is_numeric(b)) return NULL;

  if (type_can_widen_to(a, b)) return b;
  if (type_can_widen_to(b, a)) return a;

  return NULL;
}

// Building and deriving types

// What a built type is made of, which identifies it in the type table; it has no padding, as its bytes are the key.
typedef struct {
  Type *base_type;
  uint32_t kind;
  uint32_t length; // Of an array, otherwise 0
} TypeKey;

static Type *find_built_type(CompilationUnit *comp_unit, TypeKey key) {
  return st_get_len(&comp_unit->type_table, (const char *)&key, sizeof(key));
}

static Type *add_built_type(CompilationUnit *comp_unit, TypeKey key, Type *type) {
  st_set_len(&comp_unit->type_table, (const char *)&key, sizeof(key), type);
  return type;
}

static Type *build_pointer_type(CompilationUnit *comp_unit, TypeKind kind, const char *prefix, Type *base_type) {
  TypeKey key = {.base_type = base_type, .kind = kind};
  Type *existing_type = find_built_type(comp_unit, key);
  if (existing_type) return existing_type;

  size_t name_len = strlen(prefix) + strlen(base_type->name) + 1;
  char *name = arena_alloc(&comp_unit->arena, name_len);
  snprintf(name, name_len, "%s%s", prefix, base_type->name);

  Type *ptr_type = arena_alloc(&comp_unit->arena, sizeof(Type));
  *ptr_type = (Type){
    .kind = kind,
    .name = name,
    .size = 8,
    .alignment = 8,
    .pointer = {.base_type = base_type},
  };

  return add_built_type(comp_unit, key, ptr_type);
}

Type *type_pointer_to(CompilationUnit *comp_unit, Type *base_type) {
  if (base_type == type_void) return type_void_ptr;

  return build_pointer_type(comp_unit, TYPE_KIND_POINTER, "*", base_type);
}

Type *type_raw_pointer_to(CompilationUnit *comp_unit, Type *base_type) {
  return build_pointer_type(comp_unit, TYPE_KIND_RAW_POINTER, "[*]", base_type);
}

Type *type_array_of(CompilationUnit *comp_unit, Type *elem_type, uint32_t length) {
  TypeKey key = {.base_type = elem_type, .kind = TYPE_KIND_ARRAY, .length = length};
  Type *existing_type = find_built_type(comp_unit, key);
  if (existing_type) return existing_type;

  size_t name_len = strlen(elem_type->name) + 16;
  char *name = arena_alloc(&comp_unit->arena, name_len);
  snprintf(name, name_len, "[%u]%s", length, elem_type->name);

  Type *array_type = arena_alloc(&comp_unit->arena, sizeof(Type));
  *array_type = (Type){
    .kind = TYPE_KIND_ARRAY,
    .name = name,
    .array = {.elem_type = elem_type, .length = length},
  };

  return add_built_type(comp_unit, key, array_type);
}

typedef struct {
  Type type;
  TypeField fields[2];
} SliceType;

Type *type_slice_of(CompilationUnit *comp_unit, Type *elem_type) {
  TypeKey key = {.base_type = elem_type, .kind = TYPE_KIND_SLICE};
  Type *existing_type = find_built_type(comp_unit, key);
  if (existing_type) return existing_type;

  size_t name_len = strlen(elem_type->name) + 3;
  char *name = arena_alloc(&comp_unit->arena, name_len);
  snprintf(name, name_len, "[]%s", elem_type->name);

  const char *ptr_name = st_intern(&comp_unit->intern_table, "ptr");
  const char *len_name = st_intern(&comp_unit->intern_table, "len");

  SliceType *slice = arena_alloc(&comp_unit->arena, sizeof(SliceType));
  Type *ptr_type = type_raw_pointer_to(comp_unit, elem_type);

  slice->fields[SLICE_PTR_INDEX] = (TypeField){.name = ptr_name, .type = ptr_type, .offset = 0};
  slice->fields[SLICE_LEN_INDEX] = (TypeField){.name = len_name, .type = type_i64, .offset = type_void_ptr->size};

  slice->type = (Type){
    .kind = TYPE_KIND_SLICE,
    .name = name,
    .size = type_void_ptr->size + type_i64->size,
    .alignment = type_void_ptr->alignment,
    .structure = {.fields = slice->fields, .field_count = 2},
  };

  return add_built_type(comp_unit, key, &slice->type);
}

Type *type_elem(Type *type) {
  assert(type_is_indexable(type) && "type_elem: type is not indexable");

  if (type_is_raw_pointer(type)) return type->pointer.base_type;
  if (type_is_array(type)) return type->array.elem_type;
  return SLICE_ELEM_TYPE(type);
}

Type *type_default(Type *type) {
  if (type == type_untyped_int) return type_i32;
  if (type == type_untyped_float) return type_f64;
  if (type == type_null) return type_void_ptr;
  return type;
}

bool type_find_field(Type *type, const char *name, TypeField *field) {
  if (!type_has_fields(type)) {
    return false;
  }

  for (uint32_t i = 0; i < type->structure.field_count; i++) {
    if (type->structure.fields[i].name != name) continue;

    *field = type->structure.fields[i];
    return true;
  }

  return false;
}

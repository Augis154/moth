#include "gen_ir.h"

#include "ast.h"
#include "common.h"
#include "ir.h"
#include "lib/array.h"
#include "sema.h"
#include "types.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static IrType get_ir_type(IrGenContext *ctx, Type *type);

// Context and type helpers

static inline IrFunction *get_current_function(IrGenContext *ctx) {
  return &ctx->module->functions[ctx->current_function_index];
}

// The id of the aggregate with these fields, added on first use; equal fields mean equal alignment.
static IrAggId get_agg_id(IrGenContext *ctx, uint32_t alignment, const IrAggField *fields, uint32_t field_count) {
  IrModule *module = ctx->module;

  for (uint32_t i = 0; i < da_len(module->aggregates); i++) {
    IrAggregate *agg = &module->aggregates[i];
    if (da_len(agg->fields) != field_count) {
      continue;
    }

    bool matches = true;
    for (uint32_t j = 0; j < field_count; j++) {
      if (agg->fields[j].count != fields[j].count || !ir_type_equals(agg->fields[j].type, fields[j].type)) {
        matches = false;
        break;
      }
    }

    if (matches) {
      return (IrAggId){i};
    }
  }

  char *name = arena_alloc(&ctx->arena, 16);
  snprintf(name, 16, "agg%zu", da_len(module->aggregates));

  IrAggregate agg = {.name = name, .alignment = alignment, .fields = NULL};
  da_append_many(agg.fields, fields, field_count);
  da_append(module->aggregates, agg);

  return (IrAggId){(uint32_t)da_len(module->aggregates) - 1};
}

static IrAggId get_type_agg_id(IrGenContext *ctx, Type *type) {
  if (type_is_array(type)) {
    IrAggField elements = {.type = get_ir_type(ctx, type->array.elem_type), .count = type->array.length};
    return get_agg_id(ctx, type_alignment(type), &elements, 1);
  }

  assert(type_has_fields(type) && "get_type_agg_id: type is not an aggregate");

  uint32_t field_count = type->structure.field_count;
  IrAggField *fields = arena_alloc(&ctx->arena, sizeof(IrAggField) * field_count);
  for (uint32_t i = 0; i < field_count; i++) {
    fields[i] = (IrAggField){.type = get_ir_type(ctx, type->structure.fields[i].type), .count = 1};
  }

  return get_agg_id(ctx, type_alignment(type), fields, field_count);
}

// The id of the data item for a string literal, added on first use; it includes the zero byte after the text.
static IrDataId get_string_data_id(IrGenContext *ctx, const char *data, uint32_t len) {
  IrModule *module = ctx->module;
  uint32_t size = len + 1;

  // The table has no value for a missing key, so it holds the id plus one
  uintptr_t found = (uintptr_t)st_get_len(&ctx->const_data, data, size);
  if (found) {
    return (IrDataId){(uint32_t)(found - 1)};
  }

  uint32_t id = (uint32_t)da_len(module->data);
  char *name = arena_alloc(&ctx->arena, 16);
  snprintf(name, 16, "str.%u", id);

  IrData item = {.name = name, .bytes = (uint8_t *)data, .size = size, .alignment = 1, .is_const = true};
  da_append(module->data, item);
  st_set_len(&ctx->const_data, data, size, (void *)((uintptr_t)id + 1));

  return (IrDataId){id};
}

static IrType get_ir_type(IrGenContext *ctx, Type *type) {
  assert(type && "expression has no type; sema did not analyse it");

  switch (type->kind) {
  case TYPE_KIND_U8:
  case TYPE_KIND_U16:
  case TYPE_KIND_U32:
  case TYPE_KIND_U64:
  case TYPE_KIND_BOOL:
    return IR_INT(type->size, false);

  case TYPE_KIND_I8:
  case TYPE_KIND_I16:
  case TYPE_KIND_I32:
  case TYPE_KIND_I64:
    return IR_INT(type->size, true);

  case TYPE_KIND_F32:
  case TYPE_KIND_F64:
    return IR_FLOAT(type->size);

  case TYPE_KIND_UNTYPED_INT:
    return IR_I32;
  case TYPE_KIND_UNTYPED_FLOAT:
    return IR_F64;
  case TYPE_KIND_NULL:
    return IR_PTR;

  case TYPE_KIND_POINTER:
  case TYPE_KIND_RAW_POINTER:
    return IR_PTR;

  case TYPE_KIND_ARRAY:
  case TYPE_KIND_SLICE:
  case TYPE_KIND_STRUCT:
    return IR_AGG(get_type_agg_id(ctx, type));

  case TYPE_KIND_ENUM:
    return IR_INT(type->size, true);

  case TYPE_KIND_ERROR:
  case TYPE_KIND_VOID:
  case TYPE_KIND_UNDEF:
  case TYPE_KIND_FUNCTION:
    return IR_VOID;
  }

  UNREACHABLE("get_ir_type: unhandled type kind");
}

// Registers, labels and symbols

// The id of a register is its index in `reg_types`.
static IrReg new_reg(IrGenContext *ctx, IrType ir_type) {
  IrFunction *func = get_current_function(ctx);
  IrReg reg = {.id = (uint32_t)da_len(func->reg_types)};

  da_append(func->reg_types, ir_type);

  return reg;
}

static IrLabel new_label(IrGenContext *ctx) {
  return (IrLabel){.id = ctx->next_label++};
}

static void bind_symbol_slot(IrGenContext *ctx, Symbol *sym, IrReg slot) {
  assert(sym != NULL && "cannot map NULL symbol");
  assert(sym->id < da_len(ctx->symbol_to_slot) && "symbol id outside the slot table");
  // Each copy of a deferred statement binds its locals again
  assert((ctx->deferred_depth > 0 || ctx->symbol_to_slot[sym->id].id == IR_NULL_REG.id) && "symbol is already mapped");

  ctx->symbol_to_slot[sym->id] = slot;
}

static IrReg get_symbol_slot(IrGenContext *ctx, Symbol *sym) {
  assert(sym != NULL && "cannot get NULL symbol");
  assert(sym->id < da_len(ctx->symbol_to_slot) && "symbol id outside the slot table");

  IrReg slot = ctx->symbol_to_slot[sym->id];
  assert(slot.id != IR_NULL_REG.id && "symbol was never mapped to a slot");

  return slot;
}

// Binds the global `sym` to the data item that is added next.
static void bind_symbol_data(IrGenContext *ctx, Symbol *sym) {
  assert(sym != NULL && "cannot map NULL symbol");
  assert(sym->id < da_len(ctx->symbol_to_data) && "symbol id outside the data table");

  ctx->symbol_to_data[sym->id] = (IrDataId){(uint32_t)da_len(ctx->module->data)};
}

static IrDataId get_symbol_data_id(IrGenContext *ctx, Symbol *sym) {
  assert(sym != NULL && "cannot get NULL symbol");
  assert(sym->id < da_len(ctx->symbol_to_data) && "symbol id outside the data table");

  IrDataId data_id = ctx->symbol_to_data[sym->id];
  assert(ctx->module->data[data_id.id].name == sym->name && "symbol was never mapped to a data item");

  return data_id;
}

// Instructions

// Code after a jump or return is dropped until the next label.
static void append_instr(IrGenContext *ctx, IrInstr instr) {
  if (instr.op == IR_OP_LABEL) {
    ctx->block_terminated = false;
  }

  if (ctx->block_terminated) {
    return;
  }

  IrFunction *func = get_current_function(ctx);
  da_append(func->instrs, instr);

  if (instr.op == IR_OP_JUMP || instr.op == IR_OP_RETURN || instr.op == IR_OP_TRAP) {
    ctx->block_terminated = true;
  }
}

// Appends an instruction that defines a new register, and returns that register.
static IrReg append_value(IrGenContext *ctx, IrType ir_type, IrInstr instr) {
  instr.result = new_reg(ctx, ir_type);
  append_instr(ctx, instr);

  return instr.result;
}

// The arguments after the fixed ones name the fields of the instruction, such as `.arg1 = left`
#define emit_ir_instr(ctx, ir_op, ...) append_instr(ctx, (IrInstr){.op = (ir_op), __VA_ARGS__})
#define emit_ir_value(ctx, ir_op, ir_type, ...) append_value(ctx, ir_type, (IrInstr){.op = (ir_op), __VA_ARGS__})

static IrReg emit_int_const(IrGenContext *ctx, int64_t value, IrType ir_type) {
  return emit_ir_value(ctx, IR_OP_LOAD_INT, ir_type, .int_lit = value);
}

// The same bits as a u64, so that a comparison treats a negative value as huge.
static IrReg emit_as_unsigned(IrGenContext *ctx, IrReg value) {
  return emit_ir_value(ctx, IR_OP_COPY, IR_U64, .arg1 = value);
}

// Traps unless the comparison `left op right` holds.
static void emit_check(IrGenContext *ctx, IrOp op, IrReg left, IrReg right) {
  IrReg condition = emit_ir_value(ctx, op, IR_I32, .arg1 = left, .arg2 = right);

  IrLabel trap_label = new_label(ctx);
  IrLabel ok_label = new_label(ctx);

  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = ok_label, .target_false = trap_label);
  emit_ir_instr(ctx, IR_OP_LABEL, .target = trap_label);
  emit_ir_instr(ctx, IR_OP_TRAP);
  emit_ir_instr(ctx, IR_OP_LABEL, .target = ok_label);
}

// Memory

// Reserves a stack slot in the entry block and returns its address.
static IrReg queue_entry_alloc(IrGenContext *ctx, Type *type) {
  IrReg slot = new_reg(ctx, IR_PTR);

  IrInstr alloc_instr = {
    .op = IR_OP_ALLOC,
    .result = slot,
    .alloc = {.size = type_size(type), .alignment = type_alignment(type)},
  };
  da_append(ctx->entry_allocs, alloc_instr);

  return slot;
}

// An aggregate is not loaded: its value is its address.
static IrReg emit_load(IrGenContext *ctx, IrReg addr, Type *type) {
  if (type_is_aggregate(type)) {
    return addr;
  }

  return emit_ir_value(ctx, IR_OP_LOAD, get_ir_type(ctx, type), .arg1 = addr);
}

static void emit_store(IrGenContext *ctx, IrReg value, IrReg addr, Type *type) {
  if (type_is_aggregate(type)) {
    emit_ir_instr(ctx, IR_OP_MEMCPY, .arg1 = value, .arg2 = addr, .int_lit = type_size(type));
    return;
  }

  emit_ir_instr(ctx, IR_OP_STORE, .arg1 = value, .arg2 = addr);
}

// `count` must be at least 1, so the loop is tested at the bottom.
static void emit_fill(IrGenContext *ctx, IrReg base, IrReg value, Type *elem_type, uint32_t count) {
  uint32_t elem_size = type_size(elem_type);

  if (count == 1) {
    emit_store(ctx, value, base, elem_type);
    return;
  }

  IrReg size = emit_int_const(ctx, elem_size, IR_I64);
  IrReg total = emit_int_const(ctx, (int64_t)count * elem_size, IR_I64);

  IrReg end = emit_ir_value(ctx, IR_OP_ADD, IR_PTR, .arg1 = base, .arg2 = total);

  IrReg addr = emit_ir_value(ctx, IR_OP_COPY, IR_PTR, .arg1 = base);

  IrLabel start_label = new_label(ctx);
  IrLabel end_label = new_label(ctx);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = start_label);
  emit_store(ctx, value, addr, elem_type);

  // addr += elem_size, repeating while addr < end
  IrReg next_addr = emit_ir_value(ctx, IR_OP_ADD, IR_PTR, .arg1 = addr, .arg2 = size);
  emit_ir_instr(ctx, IR_OP_COPY, .result = addr, .arg1 = next_addr);

  IrReg condition = emit_ir_value(ctx, IR_OP_CMP_LT, IR_I32, .arg1 = addr, .arg2 = end);
  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = start_label, .target_false = end_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);
}

// Zeroes a value with stores as wide as its alignment allows; its size is a multiple of its alignment.
static void emit_zero(IrGenContext *ctx, IrReg base, Type *type) {
  Type *unit_type = type_alignment(type) >= 8   ? type_i64
                    : type_alignment(type) >= 4 ? type_i32
                    : type_alignment(type) >= 2 ? type_i16
                                                : type_i8;

  IrReg zero = emit_int_const(ctx, 0, IR_INT(type_size(unit_type), false));
  emit_fill(ctx, base, zero, unit_type, type_size(type) / type_size(unit_type));
}

// Fields and elements

static IrReg emit_const_offset_addr(IrGenContext *ctx, IrReg base, int64_t byte_offset) {
  assert(base.id != IR_NULL_REG.id && "emit_const_offset_addr: base is NULL");
  assert(byte_offset >= 0 && "emit_const_offset_addr: byte_offset is negative");

  if (byte_offset == 0) {
    return base;
  }

  IrReg offset = emit_int_const(ctx, byte_offset, IR_I64);
  return emit_ir_value(ctx, IR_OP_ADD, IR_PTR, .arg1 = base, .arg2 = offset);
}

// `index` is a register that holds an i64.
static IrReg emit_elem_addr(IrGenContext *ctx, IrReg base, IrReg index, int64_t elem_size) {
  assert(base.id != IR_NULL_REG.id && "emit_elem_addr: base is NULL");
  assert(index.id != IR_NULL_REG.id && "emit_elem_addr: index is NULL");
  assert(elem_size > 0 && "emit_elem_addr: elements have no size");

  IrReg offset = index;
  if (elem_size != 1) {
    IrReg size = emit_int_const(ctx, elem_size, IR_I64);
    offset = emit_ir_value(ctx, IR_OP_MUL, IR_I64, .arg1 = index, .arg2 = size);
  }

  return emit_ir_value(ctx, IR_OP_ADD, IR_PTR, .arg1 = base, .arg2 = offset);
}

static IrReg emit_field_load(IrGenContext *ctx, IrReg object, TypeField field) {
  return emit_load(ctx, emit_const_offset_addr(ctx, object, field.offset), field.type);
}

// The element count of an array or slice, as an i64.
static IrReg emit_length(IrGenContext *ctx, IrReg object, Type *type) {
  assert(object.id != IR_NULL_REG.id && "emit_length: object is NULL");
  assert((type_is_array(type) || type_is_slice(type)) && "emit_length: type is not an array or slice");

  if (type_is_array(type)) return emit_int_const(ctx, type->array.length, IR_I64);
  return emit_field_load(ctx, object, SLICE_LEN_FIELD(type));
}

// Builds a slice in a new stack slot and returns its address.
static IrReg emit_slice_value(IrGenContext *ctx, Type *slice_type, IrReg ptr, IrReg len) {
  assert(type_is_slice(slice_type) && "emit_slice_value: type is not a slice");
  assert(ptr.id != IR_NULL_REG.id && "emit_slice_value: ptr is NULL");
  assert(len.id != IR_NULL_REG.id && "emit_slice_value: len is NULL");

  IrReg slice_addr = queue_entry_alloc(ctx, slice_type);

  emit_ir_instr(ctx, IR_OP_STORE, .arg1 = ptr, .arg2 = slice_addr);

  uint32_t slice_len_offset = SLICE_LEN_FIELD(slice_type).offset;
  IrReg len_addr = emit_const_offset_addr(ctx, slice_addr, slice_len_offset);
  emit_ir_instr(ctx, IR_OP_STORE, .arg1 = len, .arg2 = len_addr);

  return slice_addr;
}

// Conversions

// Neither type can be an aggregate.
static IrOp conversion_op(IrType from_ir_type, IrType to_ir_type) {
  if (ir_type_is_float(to_ir_type)) {
    if (!ir_type_is_float(from_ir_type)) return IR_OP_ITOF;
    return from_ir_type.size < to_ir_type.size ? IR_OP_FEXT : IR_OP_FTRUNC;
  }
  if (ir_type_is_float(from_ir_type)) return IR_OP_FTOI;

  // Integers and pointers; up to 32 bits they share a register width, which already holds the extended value
  if (from_ir_type.size <= 4 && to_ir_type.size > 4) return from_ir_type.is_signed ? IR_OP_SEXT : IR_OP_ZEXT;
  return from_ir_type.size > to_ir_type.size || from_ir_type.is_signed != to_ir_type.is_signed ? IR_OP_TRUNC
                                                                                               : IR_OP_COPY;
}

static IrReg emit_array_to_slice(IrGenContext *ctx, IrReg array_addr, Type *array_type, Type *slice_type) {
  assert(type_is_array(array_type) && "emit_array_to_slice: type is not an array");
  assert(type_is_slice(slice_type) && "emit_array_to_slice: target type is not a slice");
  assert(type_equals(type_elem(array_type), type_elem(slice_type)) && "emit_array_to_slice: element types differ");

  IrReg len = emit_int_const(ctx, array_type->array.length, IR_I64);

  return emit_slice_value(ctx, slice_type, array_addr, len);
}

static IrReg emit_cast_if_needed(IrGenContext *ctx, IrReg value, Type *from_type, Type *to_type) {
  IrType from_ir_type = get_ir_type(ctx, from_type);
  IrType to_ir_type = get_ir_type(ctx, to_type);

  if (ir_type_equals(from_ir_type, to_ir_type)) {
    return value;
  }

  if (type_is_array(from_type) && type_is_slice(to_type)) {
    return emit_array_to_slice(ctx, value, from_type, to_type);
  }

  // The address of an array is already the pointer to its elements
  if (type_is_array(from_type)) {
    return value;
  }

  assert(!ir_type_is_void(from_ir_type) && !ir_type_is_void(to_ir_type) && "cast between non-value types");

  return emit_ir_value(ctx, conversion_op(from_ir_type, to_ir_type), to_ir_type, .arg1 = value);
}

// Expression handling

static IrReg emit_expr(IrGenContext *ctx, AstExpr *expr);

static IrOp get_unary_ir_op(UnaryOp op) {
  switch (op) {
  case UNOP_NEGATE:
    return IR_OP_NEGATE;
  case UNOP_NOT:
    return IR_OP_NOT;
  case UNOP_BIT_NOT:
    return IR_OP_BIT_NOT;
  }

  UNREACHABLE("get_unary_ir_op: unhandled unary operator");
}

static IrOp get_binary_ir_op(BinaryOp op) {
  switch (op) {
  case BINOP_ADD:
    return IR_OP_ADD;
  case BINOP_SUB:
    return IR_OP_SUB;
  case BINOP_MUL:
    return IR_OP_MUL;
  case BINOP_DIV:
    return IR_OP_DIV;
  case BINOP_MOD:
    return IR_OP_MOD;

  case BINOP_LESS:
    return IR_OP_CMP_LT;
  case BINOP_GREATER:
    return IR_OP_CMP_GT;
  case BINOP_EQ:
    return IR_OP_CMP_EQ;
  case BINOP_NOT_EQ:
    return IR_OP_CMP_NE;
  case BINOP_LESS_EQ:
    return IR_OP_CMP_LE;
  case BINOP_GREATER_EQ:
    return IR_OP_CMP_GE;

  case BINOP_BIT_OR:
    return IR_OP_BIT_OR;
  case BINOP_BIT_XOR:
    return IR_OP_BIT_XOR;
  case BINOP_BIT_AND:
    return IR_OP_BIT_AND;
  case BINOP_SHL:
    return IR_OP_SHL;
  case BINOP_SHR:
    return IR_OP_SHR;
  }

  UNREACHABLE("get_binary_ir_op: unhandled binary operator");
}

// The length does not count the terminating zero byte.
static IrReg emit_constant_string(IrGenContext *ctx, const AstExprLiteral *constant, Type *type) {
  const char *data = constant->string_value.data;
  uint32_t length = constant->string_value.length;

  IrDataId data_id = get_string_data_id(ctx, data, length);

  IrReg ptr = emit_ir_value(ctx, IR_OP_GLOBAL_ADDR, IR_PTR, .data = data_id);

  IrReg len = emit_int_const(ctx, length, IR_I64);

  return emit_slice_value(ctx, type, ptr, len);
}

static int64_t literal_int_value(const AstExprLiteral *literal) {
  switch (literal->kind) {
  case AST_LITERAL_INT:
    return (int64_t)(literal->int_value.negative ? 0 - literal->int_value.magnitude : literal->int_value.magnitude);
  case AST_LITERAL_CHAR:
    return literal->code_point;
  case AST_LITERAL_TRUE:
    return 1;
  case AST_LITERAL_FALSE:
  case AST_LITERAL_NULL:
    return 0;

  case AST_LITERAL_UNDEF:
    UNREACHABLE("literal_int_value: a declaration skips its undef initializer");
  case AST_LITERAL_FLOAT:
  case AST_LITERAL_STRING:
    UNREACHABLE("literal_int_value: the literal has no integer value");
  }

  UNREACHABLE("literal_int_value: unhandled literal kind");
}

static IrReg emit_constant(IrGenContext *ctx, const AstExprLiteral *constant, Type *type) {
  if (constant->kind == AST_LITERAL_STRING) {
    return emit_constant_string(ctx, constant, type);
  }

  IrType ir_type = get_ir_type(ctx, type);

  if (constant->kind == AST_LITERAL_FLOAT) {
    return emit_ir_value(ctx, IR_OP_LOAD_FLOAT, ir_type, .float_lit = constant->float_value);
  }

  return emit_int_const(ctx, literal_int_value(constant), ir_type);
}

static IrReg emit_global_addr(IrGenContext *ctx, Symbol *sym) {
  return emit_ir_value(ctx, IR_OP_GLOBAL_ADDR, IR_PTR, .data = get_symbol_data_id(ctx, sym));
}

// Builds the array in a new stack slot and returns its address.
static IrReg emit_expr_array_literal(IrGenContext *ctx, AstExpr *expr) {
  AstExprArrayLiteral *array_literal = &expr->expr_array_literal;

  Type *array_type = expr->type;
  uint32_t length = array_type->array.length;

  Type *elem_type = array_type->array.elem_type;
  uint32_t elem_size = type_size(elem_type);

  IrReg array_addr = queue_entry_alloc(ctx, array_type);

  if (array_literal->is_repeat) {

    IrReg value = emit_expr(ctx, array_literal->repeat.value);
    emit_fill(ctx, array_addr, value, elem_type, length);

    return array_addr;
  }

  uint32_t element_count = array_literal->list.element_count;

  if (element_count < array_type->array.length) {
    emit_zero(ctx, array_addr, array_type);
  }

  for (uint32_t i = 0; i < element_count; i++) {
    AstArrayElement *element = &array_literal->list.elements[i];
    IrReg value = emit_expr(ctx, element->value);

    int64_t byte_offset = (int64_t)element->index * elem_size;
    IrReg elem_addr = emit_const_offset_addr(ctx, array_addr, byte_offset);

    emit_store(ctx, value, elem_addr, elem_type);
  }

  return array_addr;
}

// Builds the struct in a new stack slot and returns its address; an omitted field is zero.
static IrReg emit_expr_struct_literal(IrGenContext *ctx, AstExpr *expr) {
  AstExprStructLiteral *struct_literal = &expr->expr_struct_literal;

  Type *struct_type = expr->type;

  IrReg struct_addr = queue_entry_alloc(ctx, struct_type);

  // Zeroes the padding too
  emit_zero(ctx, struct_addr, struct_type);

  // In the order sema lists them: the defaults, then the written fields
  for (uint32_t i = 0; i < struct_literal->field_count; i++) {
    AstExprStructLiteralField *field = &struct_literal->fields[i];
    IrReg value = emit_expr(ctx, field->value);
    IrReg field_addr = emit_const_offset_addr(ctx, struct_addr, field->offset);
    emit_store(ctx, value, field_addr, field->value->type);
  }

  return struct_addr;
}

static IrReg emit_array_access(IrGenContext *ctx, AstExpr *target_expr, AstExpr *index_expr) {
  IrReg target = emit_expr(ctx, target_expr);
  IrReg index = emit_expr(ctx, index_expr);

  Type *target_type = target_expr->type;

  if (!type_is_raw_pointer(target_type)) {
    IrReg target_length = emit_length(ctx, target, target_type);
    emit_check(ctx, IR_OP_CMP_LT, emit_as_unsigned(ctx, index), target_length);
  }

  if (type_is_slice(target_type)) {
    target = emit_field_load(ctx, target, SLICE_PTR_FIELD(target_type));
  }

  return emit_elem_addr(ctx, target, index, type_size(type_elem(target_type)));
}

// The address of a variable, `p.*`, `xs[i]` or `s.f`, whose object need not be assignable, as in `make().f`.
static IrReg emit_place_addr(IrGenContext *ctx, AstExpr *expr) {
  switch (expr->kind) {
  case AST_EXPR_IDENTIFIER: {
    Symbol *sym = expr->expr_identifier.symbol;
    return sym->kind == SYMBOL_GLOBAL_VAR ? emit_global_addr(ctx, sym) : get_symbol_slot(ctx, sym);
  }

  case AST_EXPR_DEREF:
    return emit_expr(ctx, expr->expr_deref.operand);

  case AST_EXPR_SUBSCRIPT:
    return emit_array_access(ctx, expr->expr_subscript.target, expr->expr_subscript.index);

  case AST_EXPR_MEMBER: {
    IrReg object = emit_expr(ctx, expr->expr_member.object);
    return emit_const_offset_addr(ctx, object, expr->expr_member.offset);
  }

  default:
    UNREACHABLE("emit_place_addr: the expression is not a place");
  }
}

// A missing start is 0 and a missing end is the length.
static IrReg emit_expr_slice(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_slice: expr is NULL");

  AstExprSlice *slice = &expr->expr_slice;

  Type *slice_type = expr->type;
  Type *target_type = slice->target->type;
  assert(type_is_indexable(target_type) && "sema allows only indexable types to be sliced");

  IrReg target = emit_expr(ctx, slice->target);
  IrReg data = target;

  if (type_is_slice(target_type)) {
    data = emit_field_load(ctx, target, SLICE_PTR_FIELD(target_type));
  }

  // The length of the slice, or IR_NULL_REG if it's a raw pointer.
  IrReg target_length = IR_NULL_REG;
  if (!type_is_raw_pointer(target_type)) {
    target_length = emit_length(ctx, target, target_type);
  }

  IrReg start = slice->start ? emit_expr(ctx, slice->start) : emit_int_const(ctx, 0, IR_I64);
  IrReg end = slice->end ? emit_expr(ctx, slice->end) : target_length;

  if (type_is_raw_pointer(target_type)) {
    emit_check(ctx, IR_OP_CMP_LE, start, end);
  } else {
    emit_check(ctx, IR_OP_CMP_LE, emit_as_unsigned(ctx, start), end);
    emit_check(ctx, IR_OP_CMP_LE, emit_as_unsigned(ctx, end), target_length);
  }

  IrReg base = emit_elem_addr(ctx, data, start, type_size(type_elem(slice_type)));
  IrReg len = emit_ir_value(ctx, IR_OP_SUB, IR_I64, .arg1 = end, .arg2 = start);

  return emit_slice_value(ctx, slice_type, base, len);
}

// The length of an array is not stored, so its object is only evaluated for its side effects.
static IrReg emit_expr_member(IrGenContext *ctx, AstExpr *expr) {
  AstExpr *object_expr = expr->expr_member.object;

  Type *object_type = type_strip_pointer(object_expr->type);

  if (type_is_array(object_type)) {
    emit_expr(ctx, object_expr);
    return emit_int_const(ctx, object_type->array.length, IR_I64);
  }

  return emit_load(ctx, emit_place_addr(ctx, expr), expr->type);
}

static IrReg emit_expr_call(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_call: expr is NULL");

  AstExprCall *call = &expr->expr_call;

  Symbol *callee_sym = call->symbol;
  assert(callee_sym && "emit_expr_call: sema did not resolve the callee");

  const TypeFunction *func_type = &callee_sym->type->function;

  IrReg *args = arena_alloc(&ctx->arena, sizeof(IrReg) * call->arg_count);

  for (uint32_t i = 0; i < call->arg_count; i++) {
    AstExpr *arg_expr = call->args[i];

    args[i] = emit_expr(ctx, arg_expr);

    // The ABI type of an argument comes from its register, so an aggregate address has to be typed as the aggregate
    if (type_is_aggregate(arg_expr->type)) {
      args[i] = emit_ir_value(ctx, IR_OP_COPY, get_ir_type(ctx, arg_expr->type), .arg1 = args[i]);
    }
  }

  IrReg result = emit_ir_value(ctx,
                               IR_OP_CALL,
                               get_ir_type(ctx, expr->type),
                               .call = {
                                 .callee = callee_sym->name,
                                 .args = args,
                                 .arg_count = call->arg_count,
                                 .is_variadic = func_type->is_variadic,
                                 .fixed_count = func_type->param_count,
                               });

  // Outside of calls, the address of an aggregate is a plain pointer
  return type_is_aggregate(expr->type) ? emit_ir_value(ctx, IR_OP_COPY, IR_PTR, .arg1 = result) : result;
}

static IrReg emit_expr_unary(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_unary: expr is NULL");

  AstExprUnary *unary = &expr->expr_unary;

  IrReg operand = emit_expr(ctx, unary->operand);
  return emit_ir_value(ctx, get_unary_ir_op(unary->op), get_ir_type(ctx, expr->type), .arg1 = operand);
}

// `ptr +- int` moves by whole elements and `ptr - ptr` counts them, so offsets are scaled by the pointee size.
static IrReg emit_pointer_arithmetic(IrGenContext *ctx, BinaryOp op, IrReg left, Type *left_type, IrReg right,
                                     Type *right_type) {
  bool left_is_ptr = type_is_raw_pointer(left_type);
  bool right_is_ptr = type_is_raw_pointer(right_type);

  Type *ptr_type = left_is_ptr ? left_type : right_type;
  int64_t elem_size = type_size(ptr_type->pointer.base_type);

  if (left_is_ptr && right_is_ptr) {
    IrReg bytes = emit_ir_value(ctx, IR_OP_SUB, IR_I64, .arg1 = left, .arg2 = right);

    if (elem_size == 1) {
      return bytes;
    }

    IrReg size = emit_int_const(ctx, elem_size, IR_I64);
    return emit_ir_value(ctx, IR_OP_DIV, IR_I64, .arg1 = bytes, .arg2 = size);
  }

  IrReg ptr = left_is_ptr ? left : right;
  IrReg offset = left_is_ptr ? right : left;

  if (op == BINOP_SUB) offset = emit_ir_value(ctx, IR_OP_NEGATE, IR_I64, .arg1 = offset);

  return emit_elem_addr(ctx, ptr, offset, elem_size);
}

static IrReg emit_binary_op(IrGenContext *ctx, BinaryOp op, IrReg left, Type *left_type, IrReg right, Type *right_type,
                            Type *result_type) {
  bool is_additive = op == BINOP_ADD || op == BINOP_SUB;
  if (is_additive && (type_is_raw_pointer(left_type) || type_is_raw_pointer(right_type))) {
    return emit_pointer_arithmetic(ctx, op, left, left_type, right, right_type);
  }

  return emit_ir_value(ctx, get_binary_ir_op(op), get_ir_type(ctx, result_type), .arg1 = left, .arg2 = right);
}

static IrReg emit_expr_binary(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_binary: expr is NULL");

  AstExprBinary *binary = &expr->expr_binary;

  IrReg left = emit_expr(ctx, binary->left);
  IrReg right = emit_expr(ctx, binary->right);

  return emit_binary_op(ctx, binary->op, left, binary->left->type, right, binary->right->type, expr->type);
}

// `&&` and `||` evaluate the right operand only when the left one does not decide the result.
static IrReg emit_expr_logical(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_logical: expr is NULL");

  AstExprLogical *logical = &expr->expr_logical;

  IrLabel right_label = new_label(ctx);
  IrLabel end_label = new_label(ctx);
  IrReg result = new_reg(ctx, get_ir_type(ctx, expr->type));

  IrReg left = emit_expr(ctx, logical->left);

  emit_ir_instr(ctx, IR_OP_COPY, .result = result, .arg1 = left);

  IrLabel true_label = logical->op == LOGIC_OR ? end_label : right_label;
  IrLabel false_label = logical->op == LOGIC_OR ? right_label : end_label;
  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = result, .target_true = true_label, .target_false = false_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = right_label);

  IrReg right = emit_expr(ctx, logical->right);

  emit_ir_instr(ctx, IR_OP_COPY, .result = result, .arg1 = right);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);

  return result;
}

static IrReg emit_expr_cast(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_cast: expr is NULL");

  AstExpr *operand_expr = expr->expr_cast.operand;
  IrReg operand = emit_expr(ctx, operand_expr);

  return emit_cast_if_needed(ctx, operand, operand_expr->type, expr->type);
}

static IrReg emit_expr_assign(IrGenContext *ctx, AstExpr *expr) {
  assert(expr && "emit_expr_assign: expr is NULL");

  AstExprAssign *assign = &expr->expr_assign;

  AstExpr *target_expr = assign->target;
  AstExpr *value_expr = assign->value;

  IrReg target_addr = emit_place_addr(ctx, target_expr);
  IrReg value = emit_expr(ctx, value_expr);

  Type *target_type = target_expr->type;
  if (assign->is_compound) {
    IrReg current = emit_load(ctx, target_addr, target_type);
    value = emit_binary_op(ctx, assign->compound_op, current, target_type, value, value_expr->type, target_type);
  }

  emit_store(ctx, value, target_addr, target_type);

  return value;
}

static IrReg emit_expr(IrGenContext *ctx, AstExpr *expr) {
  if (!expr) {
    return IR_NULL_REG;
  }

  if (expr->constant) {
    return emit_constant(ctx, expr->constant, expr->type);
  }

  switch (expr->kind) {
  case AST_EXPR_LITERAL:
    UNREACHABLE("emit_expr: sema gives every literal a constant value");

  // A place is read through its address; an aggregate is yielded as that address
  case AST_EXPR_IDENTIFIER:
  case AST_EXPR_DEREF:
  case AST_EXPR_SUBSCRIPT:
    return emit_load(ctx, emit_place_addr(ctx, expr), expr->type);

  case AST_EXPR_ARRAY_LITERAL:
    return emit_expr_array_literal(ctx, expr);

  case AST_EXPR_STRUCT_LITERAL:
    return emit_expr_struct_literal(ctx, expr);

  case AST_EXPR_ADDR_OF:
    return emit_place_addr(ctx, expr->expr_addr_of.operand);

  case AST_EXPR_SLICE:
    return emit_expr_slice(ctx, expr);

  case AST_EXPR_MEMBER:
    return emit_expr_member(ctx, expr);

  case AST_EXPR_CALL:
    return emit_expr_call(ctx, expr);

  case AST_EXPR_UNARY:
    return emit_expr_unary(ctx, expr);

  case AST_EXPR_BINARY:
    return emit_expr_binary(ctx, expr);

  case AST_EXPR_LOGICAL:
    return emit_expr_logical(ctx, expr);

  case AST_EXPR_CAST:
    return emit_expr_cast(ctx, expr);

  case AST_EXPR_SIZEOF:
    UNREACHABLE("emit_expr: sema gives every sizeof a constant value");

  case AST_EXPR_ASSIGN:
    return emit_expr_assign(ctx, expr);

  case AST_EXPR_INVALID:
    UNREACHABLE("emit_expr: AST_EXPR_INVALID reached IR generation");
  }

  UNREACHABLE("emit_expr: unhandled expression kind");
}

// Statement handling

static void emit_stmt(IrGenContext *ctx, AstStmt *stmt);

// Emits the deferred statements above `mark`, last first, leaving them pending for other exits.
static void emit_deferred(IrGenContext *ctx, uint32_t mark) {
  for (uint32_t i = da_len(ctx->deferred_stmts); i > mark; i--) {
    AstStmt *deferred_stmt = ctx->deferred_stmts[i - 1];
    ctx->deferred_depth++;
    emit_stmt(ctx, deferred_stmt);
    ctx->deferred_depth--;
  }
}

static void emit_stmt_block(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_block: stmt is NULL");

  AstStmtBlock *block_stmt = &stmt->stmt_block;

  uint32_t defer_mark = da_len(ctx->deferred_stmts);

  for (uint32_t i = 0; i < block_stmt->stmt_count; i++) {
    AstStmt *inner_stmt = block_stmt->stmts[i];
    emit_stmt(ctx, inner_stmt);

    if (ctx->block_terminated) break;
  }

  if (!ctx->block_terminated) {
    emit_deferred(ctx, defer_mark);
  }
  da_set_len(ctx->deferred_stmts, defer_mark);
}

static void emit_stmt_expression(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_expression: stmt is NULL");

  emit_expr(ctx, stmt->stmt_expression.expression);
}

// A variable without an initializer is zeroed; one set to `undef` is not.
static void emit_stmt_local_var(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_local_var: stmt is NULL");

  AstStmtLocalVar *local_var_stmt = &stmt->stmt_local_var;

  Symbol *sym = local_var_stmt->symbol;

  if (sym->constant != NULL) return;

  IrReg slot = queue_entry_alloc(ctx, sym->type);
  bind_symbol_slot(ctx, sym, slot);

  if (local_var_stmt->is_undef) return;

  if (!local_var_stmt->init) {
    emit_zero(ctx, slot, sym->type);
    return;
  }

  IrReg init = emit_expr(ctx, local_var_stmt->init);
  emit_store(ctx, init, slot, sym->type);
}

static void emit_stmt_return(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_return: stmt is NULL");

  AstExpr *value_expr = stmt->stmt_return.value;
  IrReg value = emit_expr(ctx, value_expr);

  if (value_expr && type_is_aggregate(value_expr->type) && da_len(ctx->deferred_stmts) > 0) {
    IrReg slot = queue_entry_alloc(ctx, value_expr->type);
    emit_store(ctx, value, slot, value_expr->type);
    value = slot;
  }

  emit_deferred(ctx, 0);

  emit_ir_instr(ctx, IR_OP_RETURN, .arg1 = value);
}

static void emit_stmt_break(IrGenContext *ctx, AstStmt *stmt) {
  UNUSED(stmt);
  assert(ctx->current_loop && "emit_stmt_break: break statement not within a loop");

  emit_deferred(ctx, ctx->current_loop->defer_mark);

  emit_ir_instr(ctx, IR_OP_JUMP, .target = ctx->current_loop->break_label);
}

static void emit_stmt_continue(IrGenContext *ctx, AstStmt *stmt) {
  UNUSED(stmt);
  assert(ctx->current_loop && "emit_stmt_continue: continue statement not within a loop");

  emit_deferred(ctx, ctx->current_loop->defer_mark);

  emit_ir_instr(ctx, IR_OP_JUMP, .target = ctx->current_loop->continue_label);
}

static void emit_stmt_defer(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_defer: stmt is NULL");

  da_append(ctx->deferred_stmts, stmt->stmt_defer.body);
}

static void emit_stmt_if(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_if: stmt is NULL");

  AstStmtIf *if_stmt = &stmt->stmt_if;

  IrLabel then_label = new_label(ctx);
  IrLabel end_label = new_label(ctx);
  IrLabel else_label = if_stmt->else_branch ? new_label(ctx) : end_label;

  IrReg condition = emit_expr(ctx, if_stmt->condition);

  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = then_label, .target_false = else_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = then_label);

  emit_stmt(ctx, if_stmt->then_branch);

  // Dropped when the then branch is terminated
  emit_ir_instr(ctx, IR_OP_JUMP, .target = end_label);

  if (if_stmt->else_branch) {
    emit_ir_instr(ctx, IR_OP_LABEL, .target = else_label);

    emit_stmt(ctx, if_stmt->else_branch);
  }

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);
}

static void emit_stmt_while(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_while: stmt is NULL");

  AstStmtWhile *while_stmt = &stmt->stmt_while;

  IrLabel start_label = new_label(ctx);
  IrLabel body_label = new_label(ctx);
  IrLabel end_label = new_label(ctx);

  Loop loop = {
    .continue_label = start_label,
    .break_label = end_label,
    .defer_mark = da_len(ctx->deferred_stmts),
    .parent = ctx->current_loop,
  };
  ctx->current_loop = &loop;

  emit_ir_instr(ctx, IR_OP_LABEL, .target = start_label);
  IrReg condition = emit_expr(ctx, while_stmt->condition);
  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = body_label, .target_false = end_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = body_label);
  emit_stmt(ctx, while_stmt->body);
  emit_ir_instr(ctx, IR_OP_JUMP, .target = start_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);
  ctx->current_loop = loop.parent;
}

static void emit_stmt_for(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_for: stmt is NULL");

  AstStmtFor *for_stmt = &stmt->stmt_for;
  Symbol *var_sym = for_stmt->var_symbol;
  Symbol *index_sym = for_stmt->index_symbol;
  assert(var_sym && "emit_stmt_for: sema did not resolve the loop variable");

  IrLabel start_label = new_label(ctx);
  IrLabel body_label = new_label(ctx);
  IrLabel step_label = new_label(ctx);
  IrLabel end_label = new_label(ctx);

  Loop loop = {
    .continue_label = step_label,
    .break_label = end_label,
    .defer_mark = da_len(ctx->deferred_stmts),
    .parent = ctx->current_loop,
  };
  ctx->current_loop = &loop;

  // The cursor walks from `first` to `end`: the counter of a range, or the address of an element
  IrType cursor_type;
  IrReg first, end, step;

  if (for_stmt->iterable) {
    Type *slice_type = for_stmt->iterable->type;
    int64_t elem_size = type_size(type_elem(slice_type));
    IrReg slice = emit_expr(ctx, for_stmt->iterable);

    cursor_type = IR_PTR;
    first = emit_field_load(ctx, slice, SLICE_PTR_FIELD(slice_type));
    IrReg len = emit_field_load(ctx, slice, SLICE_LEN_FIELD(slice_type));
    end = emit_elem_addr(ctx, first, len, elem_size);
    step = emit_int_const(ctx, elem_size, IR_I64);
  } else {
    cursor_type = get_ir_type(ctx, var_sym->type);
    first = emit_expr(ctx, for_stmt->start);
    end = emit_expr(ctx, for_stmt->end);
    step = emit_int_const(ctx, 1, cursor_type);
  }

  IrReg cursor = new_reg(ctx, cursor_type);
  emit_ir_instr(ctx, IR_OP_COPY, .result = cursor, .arg1 = first);

  IrReg var_slot = queue_entry_alloc(ctx, var_sym->type);
  bind_symbol_slot(ctx, var_sym, var_slot);

  IrReg index_slot;
  if (index_sym) {
    index_slot = queue_entry_alloc(ctx, index_sym->type);
    bind_symbol_slot(ctx, index_sym, index_slot);
    emit_store(ctx, emit_int_const(ctx, 0, IR_I64), index_slot, index_sym->type);
  }

  emit_ir_instr(ctx, IR_OP_LABEL, .target = start_label);
  IrReg condition = emit_ir_value(ctx, IR_OP_CMP_LT, IR_I32, .arg1 = cursor, .arg2 = end);
  emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = body_label, .target_false = end_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = body_label);
  IrReg value = for_stmt->iterable && !for_stmt->by_ref ? emit_load(ctx, cursor, var_sym->type) : cursor;
  emit_store(ctx, value, var_slot, var_sym->type);
  emit_stmt(ctx, for_stmt->body);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = step_label);
  IrReg next = emit_ir_value(ctx, IR_OP_ADD, cursor_type, .arg1 = cursor, .arg2 = step);
  emit_ir_instr(ctx, IR_OP_COPY, .result = cursor, .arg1 = next);

  if (index_sym) {
    IrReg index = emit_load(ctx, index_slot, index_sym->type);
    IrReg one = emit_int_const(ctx, 1, IR_I64);
    IrReg next_index = emit_ir_value(ctx, IR_OP_ADD, IR_I64, .arg1 = index, .arg2 = one);
    emit_store(ctx, next_index, index_slot, index_sym->type);
  }

  emit_ir_instr(ctx, IR_OP_JUMP, .target = start_label);

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);
  ctx->current_loop = loop.parent;
}

static void emit_stmt_match(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt_match: stmt is NULL");

  AstStmtMatch *match_stmt = &stmt->stmt_match;

  IrReg value = emit_expr(ctx, match_stmt->value);
  IrLabel end_label = new_label(ctx);

  for (uint32_t i = 0; i < match_stmt->case_count; i++) {
    AstStmtMatchCase *match_case = &match_stmt->cases[i];

    IrLabel case_label = new_label(ctx);
    IrLabel next_case_label = new_label(ctx);

    for (uint32_t j = 0; j < match_case->pattern_count; j++) {
      bool is_last = j + 1 == match_case->pattern_count;
      IrLabel next_label = is_last ? next_case_label : new_label(ctx);

      IrReg case_value = emit_expr(ctx, match_case->patterns[j]);
      IrReg condition = emit_ir_value(ctx, IR_OP_CMP_EQ, IR_I32, .arg1 = value, .arg2 = case_value);
      emit_ir_instr(ctx, IR_OP_JNZ, .arg1 = condition, .target_true = case_label, .target_false = next_label);

      if (!is_last) emit_ir_instr(ctx, IR_OP_LABEL, .target = next_label);
    }

    emit_ir_instr(ctx, IR_OP_LABEL, .target = case_label);
    emit_stmt(ctx, match_case->body);
    emit_ir_instr(ctx, IR_OP_JUMP, .target = end_label);

    emit_ir_instr(ctx, IR_OP_LABEL, .target = next_case_label);
  }

  if (match_stmt->default_body) {
    emit_stmt(ctx, match_stmt->default_body);
  } else if (match_stmt->is_exhaustive) {
    emit_ir_instr(ctx, IR_OP_TRAP);
  }

  emit_ir_instr(ctx, IR_OP_LABEL, .target = end_label);
}

static void emit_stmt(IrGenContext *ctx, AstStmt *stmt) {
  assert(stmt && "emit_stmt: stmt is NULL");

  switch (stmt->kind) {
  case AST_STMT_BLOCK:
    return emit_stmt_block(ctx, stmt);
  case AST_STMT_EXPRESSION:
    return emit_stmt_expression(ctx, stmt);
  case AST_STMT_LOCAL_VAR:
    return emit_stmt_local_var(ctx, stmt);

  case AST_STMT_RETURN:
    return emit_stmt_return(ctx, stmt);
  case AST_STMT_BREAK:
    return emit_stmt_break(ctx, stmt);
  case AST_STMT_CONTINUE:
    return emit_stmt_continue(ctx, stmt);
  case AST_STMT_DEFER:
    return emit_stmt_defer(ctx, stmt);

  case AST_STMT_IF:
    return emit_stmt_if(ctx, stmt);
  case AST_STMT_WHILE:
    return emit_stmt_while(ctx, stmt);
  case AST_STMT_FOR:
    return emit_stmt_for(ctx, stmt);
  case AST_STMT_MATCH:
    return emit_stmt_match(ctx, stmt);

  case AST_STMT_INVALID:
    UNREACHABLE("emit_stmt: AST_STMT_INVALID reached IR generation");
  }

  UNREACHABLE("emit_stmt: unhandled statement kind");
}

// Declaration handling

// Records that `offset` of `data` holds the address of `target`; relocations stay in offset order.
static void add_reloc(IrData *data, uint32_t offset, IrDataId target) {
  IrReloc reloc = {.offset = offset, .target = target};
  size_t index = da_len(data->relocs);
  while (index > 0 && data->relocs[index - 1].offset > offset) {
    index--;
  }

  da_insert(data->relocs, index, reloc);
}

static void write_constant_value(IrGenContext *ctx, IrData *data, uint32_t offset, Type *type,
                                 const AstExprLiteral *constant) {
  uint8_t *bytes = (uint8_t *)data->bytes + offset;

  if (constant->kind == AST_LITERAL_STRING) {
    int64_t len = constant->string_value.length;
    IrDataId target = get_string_data_id(ctx, constant->string_value.data, constant->string_value.length);
    add_reloc(data, offset + SLICE_PTR_FIELD(type).offset, target);
    memcpy(bytes + SLICE_LEN_FIELD(type).offset, &len, sizeof(len));
  } else if (constant->kind == AST_LITERAL_FLOAT) {
    double value = constant->float_value;
    float narrow = (float)value;
    memcpy(bytes, type_size(type) == 4 ? (void *)&narrow : (void *)&value, type_size(type));
  } else {
    int64_t value = literal_int_value(constant);
    memcpy(bytes, &value, type_size(type)); // Little-endian, so the low bytes come first
  }
}

// The bytes of `data` are already zeroed, so omitted elements and padding are skipped.
static void write_constant(IrGenContext *ctx, IrData *data, uint32_t offset, Type *type, const AstExpr *expr) {
  if (expr->constant) {
    write_constant_value(ctx, data, offset, type, expr->constant);
    return;
  }

  if (expr->kind == AST_EXPR_CAST) {
    write_constant(ctx, data, offset, type, expr->expr_cast.operand);
    return;
  }

  if (expr->kind == AST_EXPR_ARRAY_LITERAL) {
    const AstExprArrayLiteral *array_literal = &expr->expr_array_literal;
    Type *elem_type = type->array.elem_type;

    if (array_literal->is_repeat) {
      for (uint32_t i = 0; i < type->array.length; i++) {
        write_constant(ctx, data, offset + i * type_size(elem_type), elem_type, array_literal->repeat.value);
      }
      return;
    }

    for (uint32_t i = 0; i < array_literal->list.element_count; i++) {
      const AstArrayElement *element = &array_literal->list.elements[i];
      write_constant(ctx, data, offset + element->index * type_size(elem_type), elem_type, element->value);
    }
    return;
  }

  if (expr->kind == AST_EXPR_STRUCT_LITERAL) {
    const AstExprStructLiteral *struct_literal = &expr->expr_struct_literal;

    for (uint32_t i = 0; i < struct_literal->field_count; i++) {
      const AstExprStructLiteralField *field = &struct_literal->fields[i];
      write_constant(ctx, data, offset + field->offset, field->value->type, field->value);
    }
    return;
  }

  UNREACHABLE("write_constant: sema allows only constant initializers");
}

// An extern global only names a symbol defined elsewhere.
static void emit_decl_global_var(IrGenContext *ctx, AstDecl *decl) {
  assert(decl && "emit_decl_global_var: decl is NULL");

  AstDeclGlobalVar *var_decl = &decl->decl_global_var;

  Symbol *sym = decl->symbol;
  if (sym->constant != NULL) return;

  IrData data = {.name = sym->name, .is_extern = var_decl->is_extern};

  if (!data.is_extern) {
    data.size = type_size(sym->type);
    data.alignment = type_alignment(sym->type);
  }

  if (var_decl->init) {
    data.bytes = arena_calloc(&ctx->arena, data.size);
    write_constant(ctx, &data, 0, sym->type, var_decl->init);
  }

  // The initializer can add data items of its own, so the global is bound only now
  bind_symbol_data(ctx, sym);
  da_append(ctx->module->data, data);
}

// The entry-block allocations are only known after the body, so they are put in front of it last.
static void emit_decl_function(IrGenContext *ctx, AstDecl *decl) {
  assert(decl && "emit_decl_function: decl is NULL");

  AstDeclFunction *func_decl = &decl->decl_function;

  if (func_decl->is_extern) {
    return;
  }

  ctx->next_label = 1;
  ctx->current_loop = NULL;
  ctx->block_terminated = false;

  Type *return_type = decl->symbol->type->function.return_type;

  IrFunction new_func = {
    .name = decl->symbol->name,
    .return_type = get_ir_type(ctx, return_type),
    .params = NULL,
    .param_count = func_decl->param_count,
    .instrs = NULL,
    .reg_types = NULL,
  };

  da_append(new_func.reg_types, IR_VOID);
  da_append(ctx->module->functions, new_func);

  ctx->current_function_index = da_len(ctx->module->functions) - 1;

  uint32_t param_count = func_decl->param_count;

  if (param_count > 0) {
    IrFunction *func = get_current_function(ctx);
    func->params = arena_alloc(&ctx->arena, sizeof(IrReg) * param_count);

    for (uint32_t i = 0; i < param_count; i++) {
      Symbol *sym = func_decl->params[i].symbol;
      IrReg param = new_reg(ctx, get_ir_type(ctx, sym->type));
      IrReg slot = queue_entry_alloc(ctx, sym->type);
      emit_store(ctx, param, slot, sym->type);

      func->params[i] = param;
      bind_symbol_slot(ctx, sym, slot);
    }
  }

  emit_stmt(ctx, func_decl->body);

  emit_ir_instr(ctx, IR_OP_RETURN, .arg1 = IR_NULL_REG);

  IrFunction *func = get_current_function(ctx);
  da_append_many(ctx->entry_allocs, func->instrs, da_len(func->instrs));
  da_free(func->instrs);

  func->instrs = ctx->entry_allocs;
  ctx->entry_allocs = NULL;
}

static void emit_decl(IrGenContext *ctx, AstDecl *decl) {
  assert(decl && "emit_decl: decl is NULL");

  switch (decl->kind) {
  case AST_DECL_STRUCT:
  case AST_DECL_ENUM:
    return;

  case AST_DECL_GLOBAL_VAR:
    return emit_decl_global_var(ctx, decl);

  case AST_DECL_FUNCTION:
    return emit_decl_function(ctx, decl);

  case AST_DECL_INVALID:
    UNREACHABLE("emit_decl: AST_DECL_INVALID reached IR generation");
  }

  UNREACHABLE("emit_decl: unhandled declaration kind");
}

// IR generation public functions

void gen_ir_init(IrGenContext *ctx, uint32_t symbol_count) {
  ctx->arena = (Arena){0};
  st_init(&ctx->const_data, 64);

  ctx->module = NULL;
  ctx->current_function_index = 0;

  ctx->next_label = 1;

  ctx->current_loop = NULL;
  ctx->block_terminated = false;

  ctx->entry_allocs = NULL;
  ctx->deferred_stmts = NULL;
  ctx->deferred_depth = 0;

  ctx->symbol_to_slot = NULL;
  da_set_len(ctx->symbol_to_slot, symbol_count);
  for (size_t i = 0; i < da_len(ctx->symbol_to_slot); i++) {
    ctx->symbol_to_slot[i] = IR_NULL_REG;
  }

  ctx->symbol_to_data = NULL;
  da_set_len(ctx->symbol_to_data, symbol_count);
  for (size_t i = 0; i < da_len(ctx->symbol_to_data); i++) {
    ctx->symbol_to_data[i] = (IrDataId){0};
  }
}

void gen_ir_free(IrGenContext *ctx) {
  for (size_t i = 0; i < da_len(ctx->module->functions); i++) {
    IrFunction *func = &ctx->module->functions[i];
    da_free(func->instrs);
    da_free(func->reg_types);
  }

  for (size_t i = 0; i < da_len(ctx->module->aggregates); i++) {
    da_free(ctx->module->aggregates[i].fields);
  }

  for (size_t i = 0; i < da_len(ctx->module->data); i++) {
    da_free(ctx->module->data[i].relocs);
  }

  da_free(ctx->module->data);
  da_free(ctx->module->aggregates);
  da_free(ctx->module->functions);
  da_free(ctx->symbol_to_slot);
  da_free(ctx->symbol_to_data);
  da_free(ctx->entry_allocs);
  da_free(ctx->deferred_stmts);

  st_free(&ctx->const_data);
  arena_free(&ctx->arena);
}

void gen_ir(IrGenContext *ctx, AstProgram *program) {
  if (!program) {
    return;
  }

  ctx->module = arena_calloc(&ctx->arena, sizeof(IrModule));

  for (uint32_t i = 0; i < program->decl_count; i++) {
    AstDecl *decl = program->decls[i];
    if (decl->kind == AST_DECL_GLOBAL_VAR) {
      emit_decl(ctx, decl);
    }
  }

  for (uint32_t i = 0; i < program->decl_count; i++) {
    AstDecl *decl = program->decls[i];
    if (decl->kind != AST_DECL_GLOBAL_VAR) {
      emit_decl(ctx, decl);
    }
  }
}

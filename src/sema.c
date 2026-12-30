#include "sema.h"

#include "ast.h"
#include "common.h"
#include "lib/arena.h"
#include "lib/array.h"
#include "lib/str_table.h"
#include "types.h"

#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

PRINTF_LIKE(3, 4)
static void sema_error(SemaContext *ctx, SourceLoc loc, const char *format, ...) {
  va_list args;
  va_start(args, format);
  diag_vreport(&ctx->comp_unit->diags, DIAG_ERROR, loc, NULL, format, args);
  va_end(args);
}

PRINTF_LIKE(3, 4)
static void sema_note(SemaContext *ctx, SourceLoc loc, const char *format, ...) {
  va_list args;
  va_start(args, format);
  diag_vreport(&ctx->comp_unit->diags, DIAG_NOTE, loc, NULL, format, args);
  va_end(args);
}

static const char *variable_noun(bool is_const) {
  return is_const ? "constant" : "variable";
}

// Scope management functions

// Opens a nested scope and returns the start of the enclosing one for `scope_exit`.
static uint32_t scope_enter(SemaContext *ctx) {
  uint32_t outer_start = ctx->scope_start;

  ctx->scope_start = da_len(ctx->locals);
  ctx->scope_depth++;

  return outer_start;
}

// Closes the current scope; its symbols stay allocated.
static void scope_exit(SemaContext *ctx, uint32_t outer_start) {
  assert(ctx->scope_depth > 0 && "the global scope is never closed");

  da_set_len(ctx->locals, ctx->scope_start);
  ctx->scope_start = outer_start;
  ctx->scope_depth--;
}

// Interns `Owner.name`, the name a method is declared under; no source identifier contains a '.'.
static const char *mangle_name(SemaContext *ctx, Type *owner_type, const char *name) {
  const char *owner_name = type_display_name(owner_type);
  size_t length = strlen(owner_name) + 1 + strlen(name) + 1;

  ArenaMark mark = arena_mark(&ctx->comp_unit->arena);

  char *mangled = arena_alloc(&ctx->comp_unit->arena, length);
  snprintf(mangled, length, "%s.%s", owner_name, name);

  const char *interned = st_intern(&ctx->comp_unit->intern_table, mangled);

  arena_rollback(&ctx->comp_unit->arena, mark);
  return interned;
}

// Allocates a symbol that is in no scope yet; `name` must be interned.
static Symbol *symbol_new(SemaContext *ctx, const char *name, SymbolKind kind, Type *type, SourceLoc loc) {
  Symbol *sym = arena_alloc(&ctx->comp_unit->arena, sizeof(Symbol));
  *sym = (Symbol){
    .kind = kind,
    .id = ctx->next_symbol_id++,
    .loc = loc,
    .name = name,
    .type = type,
  };

  return sym;
}

// Finds `name` in the current scope only. Globals use the symbol table; nested scopes are small enough to scan.
static Symbol *scope_lookup_current(SemaContext *ctx, const char *name) {
  if (ctx->scope_depth == 0) {
    return st_get(&ctx->symbol_table, name);
  }

  for (size_t i = da_len(ctx->locals); i > ctx->scope_start; i--) {
    Symbol *sym = ctx->locals[i - 1];
    if (sym->name == name) {
      return sym;
    }
  }

  return NULL;
}

// Finds `name` in the current scope or any enclosing one.
static Symbol *scope_lookup(SemaContext *ctx, const char *name) {
  for (size_t i = da_len(ctx->locals); i > 0; i--) {
    Symbol *sym = ctx->locals[i - 1];
    if (sym->name == name) {
      return sym;
    }
  }

  return st_get(&ctx->symbol_table, name);
}

// Declares `name`, which must be interned, in the current scope; NULL if it is already declared there.
static Symbol *scope_insert(SemaContext *ctx, const char *name, SymbolKind kind, Type *type, SourceLoc loc) {
  assert(st_intern(&ctx->comp_unit->intern_table, name) == name && "scope_insert: name is not interned");

  if (scope_lookup_current(ctx, name)) {
    return NULL;
  }

  Symbol *sym = symbol_new(ctx, name, kind, type, loc);

  if (ctx->scope_depth == 0) {
    st_set(&ctx->symbol_table, name, sym);
  } else {
    da_append(ctx->locals, sym);
  }

  return sym;
}

// Reports a redeclaration and points at the first one; a builtin type has no location.
static void sema_error_redeclaration(SemaContext *ctx, SourceLoc loc, const Symbol *existing_sym) {
  if (existing_sym->loc.offset == NO_LOC.offset) {
    sema_error(ctx, loc, "'%s' is a builtin type and cannot be redeclared", existing_sym->name);
  } else {
    sema_error(ctx, loc, "Redeclaration of '%s'", existing_sym->name);
    sema_note(ctx, existing_sym->loc, "Previously declared here");
  }
}

// Declares a local or parameter; NULL after reporting a name that is already a visible local or a type.
// The name then gets the error type, so its uses report nothing more.
static Symbol *sema_declare_local(SemaContext *ctx, const char *name, Type *type, SourceLoc loc) {
  Symbol *existing_sym = scope_lookup_current(ctx, name);

  // The name was used before its declaration and reported then; take the placeholder over
  if (existing_sym && existing_sym->kind == SYMBOL_LOCAL_VAR && existing_sym->local.is_placeholder) {
    existing_sym->type = type;
    existing_sym->loc = loc;
    existing_sym->local = (SymbolLocal){0};
    return existing_sym;
  }

  if (!existing_sym) {
    Symbol *visible_sym = scope_lookup(ctx, name);
    bool is_type = visible_sym && visible_sym->kind == SYMBOL_TYPE;
    bool is_local = visible_sym && visible_sym->kind == SYMBOL_LOCAL_VAR && !visible_sym->local.is_placeholder;

    existing_sym = is_type || is_local ? visible_sym : NULL;
  }

  if (existing_sym) {
    sema_error_redeclaration(ctx, loc, existing_sym);
    scope_insert(ctx, name, SYMBOL_LOCAL_VAR, type_error, loc);
    return NULL;
  }

  return scope_insert(ctx, name, SYMBOL_LOCAL_VAR, type, loc);
}

// Expression helpers

static bool is_lvalue(const AstExpr *expr) {
  if (!expr) return false;

  switch (expr->kind) {
  case AST_EXPR_IDENTIFIER: {
    Symbol *sym = expr->expr_identifier.symbol;
    if (!sym) return false;

    return sym->kind == SYMBOL_GLOBAL_VAR || sym->kind == SYMBOL_LOCAL_VAR;
  }
  case AST_EXPR_DEREF:
    return true;

  case AST_EXPR_SUBSCRIPT: {
    const AstExpr *target = expr->expr_subscript.target;
    Type *target_type = target->type;
    return type_is_slice(target_type) || type_is_raw_pointer(target_type) || is_lvalue(target);
  }

  case AST_EXPR_MEMBER: {
    const AstExpr *object = expr->expr_member.object;
    Type *object_type = type_strip_pointer(object->type);

    if (type_is_slice(object_type) || type_is_array(object_type)) return false;
    return type_is_pointer(object->type) || is_lvalue(object);
  }

  case AST_EXPR_LITERAL:
  case AST_EXPR_ARRAY_LITERAL:
  case AST_EXPR_STRUCT_LITERAL:
  case AST_EXPR_ADDR_OF:
  case AST_EXPR_SLICE:
  case AST_EXPR_CALL:
  case AST_EXPR_UNARY:
  case AST_EXPR_BINARY:
  case AST_EXPR_LOGICAL:
  case AST_EXPR_CAST:
  case AST_EXPR_SIZEOF:
  case AST_EXPR_ASSIGN:
  case AST_EXPR_INVALID:
    return false;
  }

  UNREACHABLE("is_lvalue: unhandled expression kind");
}

// Whether `expr` is a fresh array or struct value, which is never a place.
static bool is_composite_literal(const AstExpr *expr) {
  return expr->kind == AST_EXPR_ARRAY_LITERAL || expr->kind == AST_EXPR_STRUCT_LITERAL;
}

// Whether `expr` contains a call or an assignment. Traps, such as a division by zero, do not count.
static bool expr_has_side_effects(const AstExpr *expr) {
  if (!expr || expr->constant) return false;

  switch (expr->kind) {
  case AST_EXPR_LITERAL:
  case AST_EXPR_IDENTIFIER:
  case AST_EXPR_SIZEOF:
  case AST_EXPR_INVALID:
    return false;

  case AST_EXPR_ARRAY_LITERAL: {
    const AstExprArrayLiteral *array_literal = &expr->expr_array_literal;
    if (array_literal->is_repeat) return expr_has_side_effects(array_literal->repeat.value);

    for (uint32_t i = 0; i < array_literal->list.element_count; i++) {
      if (expr_has_side_effects(array_literal->list.elements[i].value)) return true;
    }
    return false;
  }

  case AST_EXPR_STRUCT_LITERAL:
    for (uint32_t i = 0; i < expr->expr_struct_literal.field_count; i++) {
      if (expr_has_side_effects(expr->expr_struct_literal.fields[i].value)) return true;
    }
    return false;

  case AST_EXPR_ADDR_OF:
    return expr_has_side_effects(expr->expr_addr_of.operand);
  case AST_EXPR_DEREF:
    return expr_has_side_effects(expr->expr_deref.operand);
  case AST_EXPR_SUBSCRIPT:
    return expr_has_side_effects(expr->expr_subscript.target) || expr_has_side_effects(expr->expr_subscript.index);
  case AST_EXPR_SLICE:
    return expr_has_side_effects(expr->expr_slice.target) || expr_has_side_effects(expr->expr_slice.start) ||
           expr_has_side_effects(expr->expr_slice.end);
  case AST_EXPR_MEMBER:
    return expr_has_side_effects(expr->expr_member.object);

  case AST_EXPR_UNARY:
    return expr_has_side_effects(expr->expr_unary.operand);
  case AST_EXPR_BINARY:
    return expr_has_side_effects(expr->expr_binary.left) || expr_has_side_effects(expr->expr_binary.right);
  case AST_EXPR_LOGICAL:
    return expr_has_side_effects(expr->expr_logical.left) || expr_has_side_effects(expr->expr_logical.right);
  case AST_EXPR_CAST:
    return expr_has_side_effects(expr->expr_cast.operand);

  case AST_EXPR_CALL:
  case AST_EXPR_ASSIGN:
    return true;
  }

  UNREACHABLE("expr_has_side_effects: unhandled expression kind");
}

static const char *describe_expr(const AstExpr *expr) {
  switch (expr->kind) {
  case AST_EXPR_LITERAL:
    return "a literal";
  case AST_EXPR_IDENTIFIER:
    return "a name";

  case AST_EXPR_ARRAY_LITERAL:
    return "an array literal";
  case AST_EXPR_STRUCT_LITERAL:
    return "a struct literal";

  case AST_EXPR_ADDR_OF:
    return "an address-of expression";
  case AST_EXPR_DEREF:
    return "a dereference";
  case AST_EXPR_SUBSCRIPT:
    return "a subscript";
  case AST_EXPR_SLICE:
    return "a slice";
  case AST_EXPR_MEMBER:
    return expr->constant && type_is_enum(expr->type) ? "an enum variant" : "a member access";
  case AST_EXPR_CALL:
    return "a function call result";

  case AST_EXPR_UNARY:
  case AST_EXPR_BINARY:
    return "an operator expression";
  case AST_EXPR_LOGICAL:
    return "a logical operator expression";
  case AST_EXPR_CAST:
    return "a cast";
  case AST_EXPR_SIZEOF:
    return "a sizeof expression";

  case AST_EXPR_ASSIGN:
    return "an assignment";

  case AST_EXPR_INVALID:
    return "an invalid expression";
  }

  UNREACHABLE("describe_expr: unhandled expression kind");
}

static const char *describe_symbol(const Symbol *sym) {
  switch (sym->kind) {
  case SYMBOL_LOCAL_VAR:
  case SYMBOL_GLOBAL_VAR:
    return sym->is_const ? "a constant" : "a variable";
  case SYMBOL_FUNCTION:
    return "a function";
  case SYMBOL_TYPE:
    return "a type";
  }

  UNREACHABLE("describe_symbol: unhandled symbol kind");
}

// Constant folding

// Integers are folded in 128 bits, which is exact for the values of every integer type
typedef __int128 FoldInt;

// The sign and magnitude of a constant integer; false when `expr` is not one.
static bool sema_int_literal_parts(const AstExpr *expr, bool *negative, uint64_t *magnitude) {
  const AstExprLiteral *constant = expr->constant;
  if (!constant) return false;

  switch (constant->kind) {
  case AST_LITERAL_INT:
    *negative = constant->int_value.negative;
    *magnitude = constant->int_value.magnitude;
    return true;
  case AST_LITERAL_CHAR:
    *negative = false;
    *magnitude = constant->code_point;
    return true;

  case AST_LITERAL_FLOAT:
  case AST_LITERAL_STRING:
  case AST_LITERAL_TRUE:
  case AST_LITERAL_FALSE:
  case AST_LITERAL_NULL:
  case AST_LITERAL_UNDEF:
    return false;
  }

  UNREACHABLE("sema_int_literal_parts: unhandled literal kind");
}

// Whether both are constant integers of the same value.
static bool sema_int_constants_equal(const AstExpr *left, const AstExpr *right) {
  bool left_negative, right_negative;
  uint64_t left_magnitude, right_magnitude;

  if (!sema_int_literal_parts(left, &left_negative, &left_magnitude)) return false;
  if (!sema_int_literal_parts(right, &right_negative, &right_magnitude)) return false;

  return left_negative == right_negative && left_magnitude == right_magnitude;
}

// The value of a constant integer; false when `expr` is not one or does not fit an int64.
static bool sema_int_literal(const AstExpr *expr, int64_t *value) {
  bool negative;
  uint64_t magnitude;

  if (!sema_int_literal_parts(expr, &negative, &magnitude)) return false;
  if (magnitude > (negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX)) return false;

  *value = (int64_t)(negative ? 0 - magnitude : magnitude);
  return true;
}

// The value of a constant number as a float; an f32 is rounded as at run time.
static bool sema_float_literal(const AstExpr *expr, double *value) {
  bool negative;
  uint64_t magnitude;

  if (!expr->constant) return false;

  if (expr->constant->kind == AST_LITERAL_FLOAT) {
    *value = expr->constant->float_value;
  } else if (sema_int_literal_parts(expr, &negative, &magnitude)) {
    *value = negative ? -(double)magnitude : (double)magnitude;
  } else {
    return false;
  }

  if (expr->type == type_f32) *value = (float)*value;
  return true;
}

// The value of a constant bool or integer, the operands integer folding works on.
static bool sema_scalar_literal(const AstExpr *expr, FoldInt *value) {
  const AstExprLiteral *constant = expr->constant;
  bool negative;
  uint64_t magnitude;

  if (constant && (constant->kind == AST_LITERAL_TRUE || constant->kind == AST_LITERAL_FALSE)) {
    *value = constant->kind == AST_LITERAL_TRUE;
    return true;
  }

  if (!sema_int_literal_parts(expr, &negative, &magnitude)) return false;

  *value = negative ? -(FoldInt)magnitude : (FoldInt)magnitude;
  return true;
}

// An integer literal of `value`; false when its magnitude does not fit 64 bits, so no integer type holds it.
static bool sema_make_int_literal(FoldInt value, AstExprLiteral *literal) {
  bool negative = value < 0;
  FoldInt magnitude = negative ? -value : value;
  if (magnitude > UINT64_MAX) return false;

  *literal =
    (AstExprLiteral){.kind = AST_LITERAL_INT, .int_value = {.magnitude = (uint64_t)magnitude, .negative = negative}};
  return true;
}

// A float literal of `value`, rounded to `type`; false for inf and nan, which are left to run time.
static bool sema_make_float_literal(const Type *type, double value, AstExprLiteral *literal) {
  if (type == type_f32) value = (float)value;
  if (!isfinite(value)) return false;

  *literal = (AstExprLiteral){.kind = AST_LITERAL_FLOAT, .float_value = value};
  return true;
}

static AstExprLiteral sema_make_bool_literal(bool value) {
  return (AstExprLiteral){.kind = value ? AST_LITERAL_TRUE : AST_LITERAL_FALSE};
}

// Records the value of `expr`, whose node stays as it was written.
static void sema_set_constant(SemaContext *ctx, AstExpr *expr, AstExprLiteral value) {
  expr->constant = arena_alloc(&ctx->comp_unit->arena, sizeof(AstExprLiteral));
  *expr->constant = value;
}

// `order` is how the operands compare: negative, zero or positive. False for any other operator.
static bool sema_fold_comparison(BinaryOp op, int order, bool *result) {
  switch (op) {
  case BINOP_LESS:
    *result = order < 0;
    return true;
  case BINOP_GREATER:
    *result = order > 0;
    return true;
  case BINOP_EQ:
    *result = order == 0;
    return true;
  case BINOP_NOT_EQ:
    *result = order != 0;
    return true;
  case BINOP_LESS_EQ:
    *result = order <= 0;
    return true;
  case BINOP_GREATER_EQ:
    *result = order >= 0;
    return true;
  default:
    return false;
  }
}

// Computes integer arithmetic on `bits` wide operands; false when the result is not defined or overflows a FoldInt.
static bool sema_fold_int(BinaryOp op, FoldInt left, FoldInt right, uint32_t bits, FoldInt *result) {
  switch (op) {
  case BINOP_ADD:
    return !__builtin_add_overflow(left, right, result);
  case BINOP_SUB:
    return !__builtin_sub_overflow(left, right, result);
  case BINOP_MUL:
    return !__builtin_mul_overflow(left, right, result);
  case BINOP_DIV:
    if (right == 0) return false;
    *result = left / right;
    return true;
  case BINOP_MOD:
    if (right == 0) return false;
    *result = left % right;
    return true;

  case BINOP_BIT_OR:
    *result = left | right;
    return true;
  case BINOP_BIT_XOR:
    *result = left ^ right;
    return true;
  case BINOP_BIT_AND:
    *result = left & right;
    return true;
  case BINOP_SHL:
    if (right < 0 || right >= bits) return false;
    return !__builtin_mul_overflow(left, (FoldInt)1 << right, result);
  case BINOP_SHR:
    if (right < 0 || right >= bits) return false;
    *result = left >> right;
    return true;

  default:
    return false;
  }
}

// Computes float arithmetic; false for an operator that does not take floats.
static bool sema_fold_float(BinaryOp op, double left, double right, double *result) {
  switch (op) {
  case BINOP_ADD:
    *result = left + right;
    return true;
  case BINOP_SUB:
    *result = left - right;
    return true;
  case BINOP_MUL:
    *result = left * right;
    return true;
  case BINOP_DIV:
    *result = left / right;
    return true;
  default:
    return false;
  }
}

static bool sema_fold_expr_unary(const AstExpr *expr, AstExprLiteral *literal) {
  const AstExpr *operand_expr = expr->expr_unary.operand;
  FoldInt value;

  switch (expr->expr_unary.op) {
  case UNOP_NOT:
    if (!sema_scalar_literal(operand_expr, &value)) return false;
    *literal = sema_make_bool_literal(!value);
    return true;

  case UNOP_BIT_NOT:
    return sema_scalar_literal(operand_expr, &value) && sema_make_int_literal(~value, literal);

  case UNOP_NEGATE: {
    if (type_is_float(expr->type)) {
      double operand;
      return sema_float_literal(operand_expr, &operand) && sema_make_float_literal(expr->type, -operand, literal);
    }

    return sema_scalar_literal(operand_expr, &value) && sema_make_int_literal(-value, literal);
  }
  }

  UNREACHABLE("sema_fold_expr_unary: unhandled operator");
}

static bool sema_fold_expr_binary(const AstExpr *expr, AstExprLiteral *literal) {
  const AstExpr *left_expr = expr->expr_binary.left;
  const AstExpr *right_expr = expr->expr_binary.right;
  BinaryOp op = expr->expr_binary.op;
  bool truth;

  if (type_is_float(left_expr->type) || type_is_float(right_expr->type)) {
    double left, right, value;
    if (!sema_float_literal(left_expr, &left) || !sema_float_literal(right_expr, &right)) return false;

    // Float literals are always finite, so two of them are always ordered
    if (sema_fold_comparison(op, (left > right) - (left < right), &truth)) {
      *literal = sema_make_bool_literal(truth);
      return true;
    }

    return sema_fold_float(op, left, right, &value) && sema_make_float_literal(expr->type, value, literal);
  }

  FoldInt left, right, value;
  if (!sema_scalar_literal(left_expr, &left) || !sema_scalar_literal(right_expr, &right)) return false;

  if (sema_fold_comparison(op, (left > right) - (left < right), &truth)) {
    *literal = sema_make_bool_literal(truth);
    return true;
  }

  uint32_t bits = type_is_untyped(expr->type) ? 64 : type_size(expr->type) * 8;
  return sema_fold_int(op, left, right, bits, &value) && sema_make_int_literal(value, literal);
}

// The right operand only matters, and only has to be constant, when the left one does not decide the result.
static bool sema_fold_expr_logical(const AstExpr *expr, AstExprLiteral *literal) {
  bool decides = expr->expr_logical.op == LOGIC_OR;
  FoldInt value;

  if (!sema_scalar_literal(expr->expr_logical.left, &value)) return false;
  if (value != decides && !sema_scalar_literal(expr->expr_logical.right, &value)) return false;

  *literal = sema_make_bool_literal(value);
  return true;
}

static bool sema_fold_expr_cast(const AstExpr *expr, AstExprLiteral *literal) {
  const AstExpr *operand_expr = expr->expr_cast.operand;

  if (type_is_float(expr->type)) {
    double operand;
    return sema_float_literal(operand_expr, &operand) && sema_make_float_literal(expr->type, operand, literal);
  }

  // Float to integer is left to run time
  if (!(type_is_integer(expr->type) || type_is_enum(expr->type)) || type_is_float(operand_expr->type)) return false;

  FoldInt value;
  return sema_scalar_literal(operand_expr, &value) && sema_make_int_literal(value, literal);
}

// Folds an operator on constant operands, if the value fits its type.
static void sema_fold_constant(SemaContext *ctx, AstExpr *expr) {
  AstExprLiteral literal;
  bool folded;

  switch (expr->kind) {
  case AST_EXPR_UNARY:
    folded = sema_fold_expr_unary(expr, &literal);
    break;
  case AST_EXPR_BINARY:
    folded = sema_fold_expr_binary(expr, &literal);
    break;
  case AST_EXPR_LOGICAL:
    folded = sema_fold_expr_logical(expr, &literal);
    break;
  case AST_EXPR_CAST:
    folded = sema_fold_expr_cast(expr, &literal);
    break;
  default:
    return;
  }

  if (!folded) return;

  Type *value_type = type_is_enum(expr->type) ? expr->type->enumeration.base_type : expr->type;
  if (literal.kind == AST_LITERAL_INT && !type_is_untyped(expr->type) &&
      !type_int_fits(value_type, literal.int_value.negative, literal.int_value.magnitude)) {
    return;
  }

  sema_set_constant(ctx, expr, literal);
}

// Implicit conversions

// Whether the binary `expr` was left unfolded because no integer type holds its result.
static bool sema_is_overflowed_constant(const AstExpr *expr) {
  const AstExprBinary *binary = &expr->expr_binary;
  FoldInt left, right;

  if (!sema_scalar_literal(binary->left, &left) || !sema_scalar_literal(binary->right, &right)) return false;

  // A shift is also left unfolded for a count that is out of range
  if (binary->op == BINOP_SHR) return false;
  return binary->op != BINOP_SHL || (left != 0 && right > 0);
}

// Whether the value of an untyped `expr` depends on a shift done at run time, which needs an integer type.
static bool sema_has_runtime_shift(const AstExpr *expr) {
  if (expr->constant) return false;
  if (expr->kind == AST_EXPR_UNARY) return sema_has_runtime_shift(expr->expr_unary.operand);
  if (expr->kind != AST_EXPR_BINARY) return false;

  const AstExprBinary *binary = &expr->expr_binary;
  if (binary->op == BINOP_SHL || binary->op == BINOP_SHR) return !sema_is_overflowed_constant(expr);
  return sema_has_runtime_shift(binary->left) || sema_has_runtime_shift(binary->right);
}

// Reports a constant integer that does not fit `target_type`.
static void sema_check_constant_fits(SemaContext *ctx, const AstExpr *expr, Type *target_type) {
  bool negative;
  uint64_t magnitude;

  if (!type_is_integer(target_type) || type_is_internal(target_type)) return;
  if (!sema_int_literal_parts(expr, &negative, &magnitude) || type_int_fits(target_type, negative, magnitude)) return;

  if (expr->constant->kind != AST_LITERAL_CHAR) {
    sema_error(ctx,
               expr->loc,
               "Value %s%lu does not fit in '%s'",
               negative ? "-" : "",
               (unsigned long)magnitude,
               type_display_name(target_type));
  } else if (magnitude >= 32 && magnitude < 127) {
    sema_error(ctx,
               expr->loc,
               "Character '%c' (%lu) does not fit in '%s'",
               (char)magnitude,
               (unsigned long)magnitude,
               type_display_name(target_type));
  } else {
    sema_error(ctx,
               expr->loc,
               "Character U+%04lX does not fit in '%s'",
               (unsigned long)magnitude,
               type_display_name(target_type));
  }
}

// Gives an untyped expression a concrete type its value must fit, or passes the type on when it has no value.
static void sema_concretize(SemaContext *ctx, AstExpr *expr, Type *target_type) {
  if (!type_is_untyped(expr->type)) {
    return;
  }

  expr->type = target_type;

  if (expr->constant) {
    sema_check_constant_fits(ctx, expr, target_type);

    double value;
    AstExprLiteral literal;
    if (type_is_float(target_type) && sema_float_literal(expr, &value) &&
        sema_make_float_literal(target_type, value, &literal)) {
      sema_set_constant(ctx, expr, literal);
    }

    return;
  }

  switch (expr->kind) {
  case AST_EXPR_UNARY:
    sema_concretize(ctx, expr->expr_unary.operand, target_type);
    break;

  case AST_EXPR_BINARY: {
    BinaryOp op = expr->expr_binary.op;

    if (type_is_integer(target_type) && sema_is_overflowed_constant(expr)) {
      sema_error(ctx, expr->loc, "Constant expression overflows '%s'", type_display_name(target_type));
      break;
    }

    // A float cannot be shifted, so the literal cannot take the type
    if (type_is_float(target_type) && (op == BINOP_SHL || op == BINOP_SHR)) {
      if (sema_is_overflowed_constant(expr)) {
        sema_error(ctx, expr->loc, "Constant expression overflows '%s'", type_display_name(type_u64));
      } else {
        sema_error(ctx, expr->loc, "Cannot implicitly convert a shift to '%s'", type_display_name(target_type));
      }
      break;
    }

    sema_concretize(ctx, expr->expr_binary.left, target_type);
    sema_concretize(ctx, expr->expr_binary.right, target_type);
    break;
  }

  // The rest have no untyped operands to pass the type on to
  case AST_EXPR_LITERAL:
  case AST_EXPR_IDENTIFIER:
  case AST_EXPR_ARRAY_LITERAL:
  case AST_EXPR_STRUCT_LITERAL:
  case AST_EXPR_ADDR_OF:
  case AST_EXPR_DEREF:
  case AST_EXPR_SUBSCRIPT:
  case AST_EXPR_SLICE:
  case AST_EXPR_MEMBER:
  case AST_EXPR_CALL:
  case AST_EXPR_LOGICAL:
  case AST_EXPR_CAST:
  case AST_EXPR_SIZEOF:
  case AST_EXPR_ASSIGN:
  case AST_EXPR_INVALID:
    break;
  }
}

// Makes `*slot` usable as `to_type`: untyped expressions take the concrete type, others get an implicit cast node.
static void sema_coerce(SemaContext *ctx, AstExpr **slot, Type *to_type) {
  AstExpr *expr = *slot;
  Type *from_type = expr->type;

  if (from_type == type_error || to_type == type_error) {
    return;
  }

  if (type_is_untyped(from_type)) {
    sema_concretize(ctx, expr, type_default(to_type));
    return;
  }

  if (!type_equals(from_type, to_type)) {
    AstExpr *cast_expr = ast_expr_new(&ctx->comp_unit->arena, AST_EXPR_CAST, expr->loc);
    cast_expr->expr_cast.operand = expr;
    cast_expr->expr_cast.implicit = true;
    cast_expr->type = to_type;

    sema_fold_constant(ctx, cast_expr);
    *slot = cast_expr;
  }
}

// Storage and array types

// Returns `type` if a value of it can be stored, or type_error after reporting it; `what` is such as "variable".
static Type *sema_require_storage(SemaContext *ctx, SourceLoc loc, const char *what, const char *name, Type *type) {
  if (type_has_storage(type)) {
    return type;
  }

  if (type->kind == TYPE_KIND_FUNCTION) {
    sema_error(ctx, loc, "'%s' is a function, not a value (did you mean to call it?)", type_display_name(type));
    return type_error;
  }

  sema_error(ctx, loc, "Cannot declare %s '%s' of type '%s'", what, name, type_display_name(type));
  return type_error;
}

// The largest array or struct in bytes, so that every offset fits a signed 32-bit displacement.
#define TYPE_MAX_SIZE INT32_MAX

// Reports an array above the size limit; returns whether it fits.
static bool sema_check_array_size(SemaContext *ctx, SourceLoc loc, Type *elem_type, uint32_t elem_size,
                                  uint64_t length) {
  if (length <= TYPE_MAX_SIZE / elem_size) return true;

  sema_error(ctx, loc, "Array of %llu '%s' is too large", (unsigned long long)length, type_display_name(elem_type));
  return false;
}

// Builds `[length]elem_type`; type_error after an error. The size is checked later if the element has no layout yet.
static Type *sema_array_of(SemaContext *ctx, SourceLoc loc, Type *elem_type, uint64_t length) {
  if (elem_type == type_error) {
    return type_error;
  }

  if (!type_has_storage(elem_type)) {
    sema_error(ctx, loc, "Cannot make an array of '%s'", type_display_name(elem_type));
    return type_error;
  }

  // An element takes at least a byte, so the check also keeps the length within 32 bits
  bool is_complete = type_is_complete(elem_type);
  if (!sema_check_array_size(ctx, loc, elem_type, is_complete ? type_size(elem_type) : 1, length)) {
    return type_error;
  }

  Type *array_type = type_array_of(ctx->comp_unit, elem_type, (uint32_t)length);

  if (!is_complete) {
    da_append(ctx->pending_arrays, ((PendingArray){.type = array_type, .loc = loc}));
  }

  return array_type;
}

// Expression semantic analysis functions

static bool sema_resolve_decl(SemaContext *ctx, AstDecl *decl);
static bool sema_complete_type(SemaContext *ctx, Type *type);

static Type *sema_expr_literal(SemaContext *ctx, AstExpr *expr) {
  expr->constant = &expr->expr_literal;

  switch (expr->expr_literal.kind) {
  case AST_LITERAL_INT:
    return type_untyped_int;
  case AST_LITERAL_FLOAT:
    return type_untyped_float;
  case AST_LITERAL_CHAR:
    return type_untyped_int;
  case AST_LITERAL_STRING:
    return type_slice_of(ctx->comp_unit, type_u8);

  case AST_LITERAL_TRUE:
  case AST_LITERAL_FALSE:
    return type_bool;

  case AST_LITERAL_NULL:
    return type_null;
  case AST_LITERAL_UNDEF:
    return type_undef;
  }

  sema_error(ctx, expr->loc, "Unknown literal type");
  return type_error;
}

static Type *sema_expr_identifier(SemaContext *ctx, AstExpr *expr) {
  AstExprIdentifier *identifier = &expr->expr_identifier;

  Symbol *sym = scope_lookup(ctx, identifier->name);
  if (!sym) {
    sema_error(ctx, expr->loc, "Undefined identifier '%s'", identifier->name);

    Symbol *placeholder_sym = scope_insert(ctx, identifier->name, SYMBOL_LOCAL_VAR, type_error, expr->loc);
    placeholder_sym->local.is_placeholder = true;
    return type_error;
  }

  if (sym->kind == SYMBOL_TYPE) {
    const char *kind = type_is_enum(sym->type) ? "an enum" : "a type";
    sema_error(ctx, expr->loc, "'%s' is %s, not a value", identifier->name, kind);
    return type_error;
  }

  if (sym->kind == SYMBOL_FUNCTION) {
    sema_error(ctx, expr->loc, "'%s' is a function, not a value (did you mean to call it?)", identifier->name);
    return type_error;
  }

  if (sym->kind == SYMBOL_GLOBAL_VAR && sym->is_const && !sema_resolve_decl(ctx, sym->decl)) {
    return type_error;
  }

  if (sym->kind == SYMBOL_GLOBAL_VAR && !sym->constant && !ctx->current_function) {
    sema_error(ctx, expr->loc, "Global %s '%s' cannot be used in a constant", variable_noun(sym->is_const), sym->name);
    return type_error;
  }

  identifier->symbol = sym;
  expr->constant = sym->constant;

  return sym->type;
}

// Whether `expr` is a constant integer; reports `message` when it is not.
static bool sema_is_literal_index(SemaContext *ctx, AstExpr *expr, const char *message) {
  if (!expr->type) sema_expr(ctx, expr);
  if (expr->type == type_error) return false;

  if (expr->constant && expr->constant->kind == AST_LITERAL_INT) return true;

  sema_error(ctx, expr->loc, "%s", message);
  return false;
}

// Length of an array literal, or -1 after an error; sets the `index` of each element of a list.
static int64_t sema_array_literal_length(SemaContext *ctx, AstExpr *expr) {
  AstExprArrayLiteral *array_literal = &expr->expr_array_literal;

  if (array_literal->is_repeat) {
    AstExpr *length_expr = array_literal->repeat.length_expr;

    if (!sema_is_literal_index(ctx, length_expr, "Array repeat length must be an integer literal")) return -1;

    int64_t length;
    if (!sema_int_literal(length_expr, &length) || length <= 0 || length > UINT32_MAX) {
      sema_error(ctx, length_expr->loc, "Array length must be between 1 and 2^32 - 1");
      return -1;
    }

    return length;
  }

  AstArrayElement *elements = array_literal->list.elements;
  uint32_t element_count = array_literal->list.element_count;
  int64_t next_index = 0;
  int64_t length = 0;

  for (uint32_t i = 0; i < element_count; i++) {
    AstExpr *index_expr = elements[i].index_expr;

    if (index_expr) {
      if (!sema_is_literal_index(ctx, index_expr, "Array index must be an integer literal")) return -1;

      if (!sema_int_literal(index_expr, &next_index) || next_index < 0 || next_index >= UINT32_MAX) {
        sema_error(ctx, index_expr->loc, "Array index is out of range");
        return -1;
      }
    }

    if (next_index >= UINT32_MAX) {
      sema_error(ctx, elements[i].loc, "Array index is out of range");
      return -1;
    }

    elements[i].index = (uint32_t)next_index++;
    if (next_index > length) length = next_index;
  }

  if (array_literal->list.is_sparse) {
    for (uint32_t i = 0; i < element_count; i++) {
      for (uint32_t j = 0; j < i; j++) {
        if (elements[i].index == elements[j].index) {
          sema_error(ctx, elements[i].loc, "Array index is initialized twice");
          return -1;
        }
      }
    }
  }

  if (length == 0) {
    sema_error(ctx, expr->loc, "An array literal needs at least one element");
    return -1;
  }

  return length;
}

// The value of element `i`; a repeat literal has a single value shared by every element.
static AstExpr **array_literal_value_slot(AstExpr *expr, uint32_t i) {
  AstExprArrayLiteral *array_literal = &expr->expr_array_literal;

  return array_literal->is_repeat ? &array_literal->repeat.value : &array_literal->list.elements[i].value;
}

static bool sema_literal_value_coerce(SemaContext *ctx, AstExpr **slot, Type *type, Type *elem_type, uint32_t i) {
  if (type == type_error) {
    return false;
  }

  if (!type_can_widen_to(type, elem_type)) {
    sema_error(ctx,
               (*slot)->loc,
               "Array element %u of type '%s' cannot convert to '%s'",
               i,
               type_display_name(type),
               type_display_name(elem_type));
    return false;
  }

  sema_coerce(ctx, slot, elem_type);
  return true;
}

// The common type of the values of an array literal without a hint; type_error after an error.
static Type *sema_array_literal_elem_type(SemaContext *ctx, AstExpr *expr, uint32_t value_count) {
  Type *elem_type = NULL;

  for (uint32_t i = 0; i < value_count; i++) {
    AstExpr *value = *array_literal_value_slot(expr, i);
    Type *type = sema_expr_hint(ctx, value, elem_type);

    if (type == type_error) {
      return type_error;
    }

    Type *common_type = !elem_type || type_equals(elem_type, type) ? type : type_common(elem_type, type);
    if (!common_type) {
      sema_error(ctx,
                 value->loc,
                 "Array element %u of type '%s' does not match '%s'",
                 i,
                 type_display_name(type),
                 type_display_name(elem_type));
      return type_error;
    }

    elem_type = common_type;
  }

  return type_default(elem_type);
}

// Types `[a, b]`, `[i: a]` and `[v; n]`: values convert to the element type of `hint`, or to their common type.
static Type *sema_expr_array_literal(SemaContext *ctx, AstExpr *expr, Type *hint) {
  AstExprArrayLiteral *array_literal = &expr->expr_array_literal;

  bool is_repeat = array_literal->is_repeat;

  int64_t length = sema_array_literal_length(ctx, expr);
  if (length < 0) {
    return type_error;
  }

  uint32_t value_count = is_repeat ? 1 : array_literal->list.element_count;

  if (hint == type_error) {
    for (uint32_t i = 0; i < value_count; i++) {
      sema_expr(ctx, *array_literal_value_slot(expr, i));
    }
    return type_error;
  }

  if (hint && type_is_slice(hint)) {
    Type *slice_elem_type = type_elem(hint);
    hint = sema_array_of(ctx, expr->loc, slice_elem_type, length);
    if (hint == type_error) {
      return type_error;
    }
  }

  Type *elem_type = NULL;

  if (hint) {
    if (!type_is_array(hint)) {
      sema_error(ctx, expr->loc, "Cannot convert an array literal to '%s'", type_display_name(hint));
      return type_error;
    }

    bool is_sparse = !is_repeat && array_literal->list.is_sparse;
    if (is_sparse ? length > hint->array.length : length != hint->array.length) {
      sema_error(ctx,
                 expr->loc,
                 "Array literal has %lld elements, but '%s' has %u",
                 (long long)length,
                 type_display_name(hint),
                 hint->array.length);
      return type_error;
    }

    elem_type = hint->array.elem_type;
  } else {
    elem_type = sema_array_literal_elem_type(ctx, expr, value_count);
    if (elem_type == type_error) return type_error;
  }

  bool values_ok = true;

  for (uint32_t i = 0; i < value_count; i++) {
    AstExpr **slot = array_literal_value_slot(expr, i);
    Type *type = hint ? sema_expr_hint(ctx, *slot, elem_type) : (*slot)->type;
    values_ok &= sema_literal_value_coerce(ctx, slot, type, elem_type, i);
  }

  if (!values_ok) {
    return type_error;
  }

  return hint ? hint : sema_array_of(ctx, expr->loc, elem_type, length);
}

// Reports field `index` of a struct literal if an earlier one has the same name.
static bool sema_is_duplicate_literal_field(SemaContext *ctx, const AstExprStructLiteral *struct_literal,
                                            Type *struct_type, uint32_t index) {
  const AstExprStructLiteralField *field = &struct_literal->fields[index];

  for (uint32_t i = 0; i < index; i++) {
    if (struct_literal->fields[i].name.text != field->name.text) continue;

    sema_error(ctx,
               field->name.loc,
               "Duplicate field '%s' in struct literal for '%s'",
               field->name.text,
               type_display_name(struct_type));
    sema_note(ctx, struct_literal->fields[i].name.loc, "Previous initialiser is here");

    return true;
  }

  return false;
}

// The struct type of a literal, from its name or else from `hint`; type_error after an error.
static Type *sema_struct_literal_type(SemaContext *ctx, const AstExpr *expr, Type *hint) {
  AstType *ast_type = expr->expr_struct_literal.type;

  if (ast_type) {
    Type *named_type = sema_type(ctx, ast_type);

    if (named_type != type_error && !type_is_struct(named_type)) {
      sema_error(ctx, ast_type->loc, "Type '%s' is not a struct", type_display_name(named_type));
      return type_error;
    }

    return named_type;
  }

  if (!hint) {
    sema_error(ctx, expr->loc, "Cannot type a struct literal without a struct name or a type hint");
    return type_error;
  }

  if (!type_is_struct(hint)) {
    sema_error(ctx, expr->loc, "Cannot convert a struct literal to '%s'", type_display_name(hint));
    return type_error;
  }

  return sema_complete_type(ctx, hint) ? hint : type_error;
}

// Types field `index` of a struct literal and converts it to the declared type of that field.
static void sema_struct_literal_field(SemaContext *ctx, AstExprStructLiteral *struct_literal, Type *struct_type,
                                      uint32_t index) {
  AstExprStructLiteralField *field = &struct_literal->fields[index];

  const char *field_name = field->name.text ? field->name.text : struct_type->structure.fields[index].name;

  const TypeField *type_field = type_find_field(struct_type, field_name);
  if (!type_field) {
    sema_error(ctx, field->name.loc, "Struct '%s' has no field '%s'", type_display_name(struct_type), field_name);
    sema_note(ctx, struct_type->structure.decl->name.loc, "'%s' is declared here", type_display_name(struct_type));
    return;
  }

  if (field->name.text && sema_is_duplicate_literal_field(ctx, struct_literal, struct_type, index)) return;

  Type *value_type = sema_expr_hint(ctx, field->value, type_field->type);
  if (value_type == type_error) return;

  if (!type_can_widen_to(value_type, type_field->type)) {
    sema_error(ctx,
               field->value->loc,
               "Field '%s' of struct '%s' expects type '%s', but got '%s'",
               field_name,
               type_display_name(struct_type),
               type_display_name(type_field->type),
               type_display_name(value_type));
    return;
  }

  sema_coerce(ctx, &field->value, type_field->type);
  field->offset = type_field->offset;
}

// Types `Name.{ field: value }` or `Name.{ value }`; an omitted field takes its default, or zero.
static Type *sema_expr_struct_literal(SemaContext *ctx, AstExpr *expr, Type *hint) {
  AstExprStructLiteral *struct_literal = &expr->expr_struct_literal;

  uint32_t field_count = struct_literal->field_count;

  if (hint == type_error) {
    for (uint32_t i = 0; i < field_count; i++) {
      sema_expr(ctx, struct_literal->fields[i].value);
    }
    return type_error;
  }

  Type *struct_type = sema_struct_literal_type(ctx, expr, hint);
  if (struct_type == type_error) return type_error;

  if (field_count > struct_type->structure.field_count) {
    sema_error(ctx, expr->loc, "Struct literal for '%s' has too many fields", type_display_name(struct_type));
    return type_error;
  }

  bool has_named = false, has_positional = false;
  for (uint32_t i = 0; i < field_count; i++) {
    if (struct_literal->fields[i].name.text == NULL) {
      has_positional = true;
    } else {
      has_named = true;
    }
  }

  if (has_named && has_positional) {
    sema_error(
      ctx, expr->loc, "Cannot mix named and unnamed fields in struct literal for '%s'", type_display_name(struct_type));
    return type_error;
  }

  for (uint32_t i = 0; i < field_count; i++) {
    sema_struct_literal_field(ctx, struct_literal, struct_type, i);
  }

  da_append(ctx->struct_literals, expr);

  return struct_type;
}

// The type of `&x`, whose operand is already typed.
static Type *sema_type_addr_of(SemaContext *ctx, const AstExpr *expr) {
  const AstExpr *operand = expr->expr_addr_of.operand;

  if (operand->type == type_error) {
    return type_error;
  }

  if (!is_lvalue(operand)) {
    sema_error(ctx, expr->loc, "Cannot take the address of %s", describe_expr(operand));
    return type_error;
  }

  if (operand->kind == AST_EXPR_IDENTIFIER && operand->expr_identifier.symbol->is_const &&
      !type_is_struct(operand->type) && !type_is_array(operand->type)) {
    sema_error(ctx, expr->loc, "Cannot take the address of constant '%s'", operand->expr_identifier.name);
    return type_error;
  }

  return type_pointer_to(ctx->comp_unit, operand->type);
}

static Type *sema_expr_addr_of(SemaContext *ctx, AstExpr *expr) {
  AstExpr *operand = expr->expr_addr_of.operand;

  if (is_composite_literal(operand)) {
    sema_error(ctx, expr->loc, "Cannot take the address of %s", describe_expr(operand));
    return type_error;
  }

  sema_expr(ctx, operand);

  return sema_type_addr_of(ctx, expr);
}

// The type of `p.*`, whose operand is already typed.
static Type *sema_type_deref(SemaContext *ctx, const AstExpr *expr) {
  Type *operand_type = expr->expr_deref.operand->type;

  if (operand_type == type_error) {
    return type_error;
  }

  if (operand_type->kind != TYPE_KIND_POINTER) {
    sema_error(ctx, expr->loc, "Cannot dereference non-pointer type '%s'", type_display_name(operand_type));
    return type_error;
  }

  if (!type_has_storage(operand_type->pointer.base_type)) {
    sema_error(ctx, expr->loc, "Cannot dereference '%s'", type_display_name(operand_type));
    return type_error;
  }

  return operand_type->pointer.base_type;
}

static Type *sema_expr_deref(SemaContext *ctx, AstExpr *expr) {
  sema_expr(ctx, expr->expr_deref.operand);

  return sema_type_deref(ctx, expr);
}

// Types `xs[i]` for an array, a slice or a `[*]T`; the index is converted to i64.
static Type *sema_expr_subscript(SemaContext *ctx, AstExpr *expr) {
  AstExprSubscript *subscript = &expr->expr_subscript;

  Type *target_type = sema_expr(ctx, subscript->target);
  Type *index_type = sema_expr(ctx, subscript->index);

  if (target_type == type_error || index_type == type_error) {
    return type_error;
  }

  if (!type_is_indexable(target_type)) {
    sema_error(ctx, expr->loc, "Cannot subscript type '%s'", type_display_name(target_type));
    return type_error;
  }

  if (!type_is_integer(index_type)) {
    sema_error(ctx, expr->loc, "Array index must be an integer, got '%s'", type_display_name(index_type));
    return type_error;
  }

  int64_t index_value;
  bool index_is_const = sema_int_literal(subscript->index, &index_value);

  if (target_type->kind == TYPE_KIND_ARRAY && index_is_const &&
      (index_value < 0 || (uint64_t)index_value >= target_type->array.length)) {
    sema_error(ctx,
               subscript->index->loc,
               "Array index %lld is out of bounds for '%s'",
               (long long)index_value,
               type_display_name(target_type));
    return type_error;
  }

  sema_coerce(ctx, &subscript->index, type_i64);

  return type_elem(target_type);
}

// Types a slice bound and converts it to i64; false after an error.
static bool sema_slice_bound(SemaContext *ctx, AstExpr **slot, const char *which) {
  assert(slot && *slot && "sema_slice_bound: bound is missing");

  Type *type = sema_expr(ctx, *slot);

  if (type == type_error) {
    return false;
  }

  if (!type_is_integer(type)) {
    sema_error(ctx, (*slot)->loc, "Slice %s index must be an integer, got '%s'", which, type_display_name(type));
    return false;
  }

  sema_coerce(ctx, slot, type_i64);
  return true;
}

// Reports constant bounds that are negative, past the end of an array, or out of order.
static bool sema_check_slice_bounds(SemaContext *ctx, AstExpr *expr, Type *target_type) {
  assert(type_is_indexable(target_type) && "sema_check_slice_bounds: target is not indexable");

  AstExprSlice *slice = &expr->expr_slice;

  AstExpr *bounds[] = {slice->start, slice->end};
  const char *names[] = {"start", "end"};
  int64_t values[2] = {0, 0};
  bool is_const[2] = {false, false};

  for (int i = 0; i < 2; i++) {
    if (!bounds[i] || !sema_int_literal(bounds[i], &values[i])) {
      continue;
    }

    is_const[i] = true;

    bool past_end = type_is_array(target_type) && (uint64_t)values[i] > target_type->array.length;
    if (values[i] < 0 || past_end) {
      sema_error(ctx,
                 bounds[i]->loc,
                 "Slice %s index %lld is out of bounds for '%s'",
                 names[i],
                 (long long)values[i],
                 type_display_name(target_type));
      return false;
    }
  }

  if (is_const[0] && is_const[1] && values[0] > values[1]) {
    sema_error(ctx,
               expr->loc,
               "Slice start index %lld is greater than end index %lld",
               (long long)values[0],
               (long long)values[1]);
    return false;
  }

  return true;
}

// Types `xs[start:end]` for an array, a slice or a `[*]T`, which needs an `end`.
static Type *sema_expr_slice(SemaContext *ctx, AstExpr *expr) {
  AstExprSlice *slice = &expr->expr_slice;

  Type *target_type = sema_expr(ctx, slice->target);

  if (target_type == type_error) {
    return type_error;
  }

  if (!type_is_indexable(target_type)) {
    sema_error(ctx, expr->loc, "Cannot slice type '%s'", type_display_name(target_type));
    return type_error;
  }

  if (type_is_raw_pointer(target_type) && !slice->end) {
    sema_error(ctx, expr->loc, "Slicing '%s' needs an end index", type_display_name(target_type));
    return type_error;
  }

  if (slice->start && !sema_slice_bound(ctx, &slice->start, "start")) {
    return type_error;
  }

  if (slice->end && !sema_slice_bound(ctx, &slice->end, "end")) {
    return type_error;
  }

  if (!sema_check_slice_bounds(ctx, expr, target_type)) {
    return type_error;
  }

  return type_slice_of(ctx->comp_unit, type_elem(target_type));
}

// The type symbol that `expr` names, or NULL if it is not a type name.
static Symbol *sema_named_type_sym(SemaContext *ctx, AstExpr *expr) {
  if (expr->kind != AST_EXPR_IDENTIFIER) return NULL;

  Symbol *sym = scope_lookup(ctx, expr->expr_identifier.name);
  return sym && sym->kind == SYMBOL_TYPE ? sym : NULL;
}

// Finds a method of `owner_type`, or reports that there is none.
static Symbol *sema_find_method(SemaContext *ctx, Type *owner_type, AstName name) {
  Symbol *method_sym = st_get(&ctx->symbol_table, mangle_name(ctx, owner_type, name.text));
  if (!method_sym) {
    sema_error(ctx, name.loc, "Type '%s' has no method named '%s'", type_display_name(owner_type), name.text);
  }

  if (method_sym && !sema_resolve_decl(ctx, method_sym->decl)) return NULL;

  return method_sym;
}

// `Enum.VARIANT`, which is the constant value of the variant.
static Type *sema_enum_variant(SemaContext *ctx, AstExpr *expr, const Symbol *type_sym) {
  if (!sema_resolve_decl(ctx, type_sym->decl)) return type_error;

  AstName name = expr->expr_member.member;
  const TypeEnumVariant *variant = type_find_variant(type_sym->type, name.text);

  if (!variant) {
    sema_error(ctx, name.loc, "Enum '%s' has no variant named '%s'", type_display_name(type_sym->type), name.text);
    return type_error;
  }

  if (!variant->value) return type_error;

  sema_set_constant(ctx, expr, *variant->value->constant);
  return type_sym->type;
}

// The length of an array is a constant, unless its object has side effects to keep.
static Type *sema_expr_member(SemaContext *ctx, AstExpr *expr) {
  AstExprMember *member = &expr->expr_member;

  // `Type.method` is only valid as the callee of a call
  Symbol *type_sym = sema_named_type_sym(ctx, member->object);
  if (type_sym) {
    if (type_is_enum(type_sym->type)) return sema_enum_variant(ctx, expr, type_sym);

    Symbol *method_sym = sema_find_method(ctx, type_sym->type, member->member);

    if (method_sym) {
      sema_error(ctx, expr->loc, "'%s' is a function, not a value (did you mean to call it?)", method_sym->name);
    }

    return type_error;
  }

  Type *object_type = sema_expr(ctx, member->object);
  if (object_type == type_error) {
    return type_error;
  }

  object_type = type_strip_pointer(object_type);

  if (type_is_array(object_type) && strcmp(member->member.text, "len") == 0) {
    if (!expr_has_side_effects(member->object)) {
      AstExprLiteral length = {.kind = AST_LITERAL_INT, .int_value.magnitude = object_type->array.length};
      sema_set_constant(ctx, expr, length);
    }

    return type_i64;
  }

  const TypeField *field = type_find_field(object_type, member->member.text);
  if (!field) {
    sema_error(ctx,
               member->member.loc,
               "Type '%s' has no field named '%s'",
               type_display_name(object_type),
               member->member.text);
    // A slice has no declaration to point at
    if (type_is_struct(object_type) && object_type->structure.decl) {
      sema_note(ctx, object_type->structure.decl->name.loc, "'%s' is declared here", type_display_name(object_type));
    }
    return type_error;
  }

  member->offset = field->offset;

  return field->type;
}

// Analyses the arguments of an unresolved call, so that errors inside them are still reported.
static void sema_call_args(SemaContext *ctx, AstExpr *expr) {
  AstExprCall *call = &expr->expr_call;

  for (uint32_t i = 0; i < call->arg_count; i++) {
    sema_expr(ctx, call->args[i]);
  }
}

// The type an argument for `...` is passed as, with the C default promotions; NULL when it cannot be passed.
static Type *variadic_promoted_type(Type *type) {
  switch (type->kind) {
  case TYPE_KIND_U8:
  case TYPE_KIND_U16:
  case TYPE_KIND_I8:
  case TYPE_KIND_I16:
  case TYPE_KIND_BOOL:
    return type_i32;
  case TYPE_KIND_F32:
    return type_f64;

  case TYPE_KIND_U32:
  case TYPE_KIND_U64:
  case TYPE_KIND_I32:
  case TYPE_KIND_I64:
  case TYPE_KIND_F64:
  case TYPE_KIND_POINTER:
  case TYPE_KIND_RAW_POINTER:
  case TYPE_KIND_STRUCT:
    return type;

  case TYPE_KIND_UNTYPED_INT:
  case TYPE_KIND_UNTYPED_FLOAT:
  case TYPE_KIND_NULL:
  case TYPE_KIND_ARRAY:
  case TYPE_KIND_SLICE:
  case TYPE_KIND_ENUM:
  case TYPE_KIND_ERROR:
  case TYPE_KIND_VOID:
  case TYPE_KIND_UNDEF:
  case TYPE_KIND_FUNCTION:
    return NULL;
  }

  UNREACHABLE("variadic_promoted_type: unhandled type kind");
}

// Wraps `object` in `&object` or `object.*`; NULL after an error.
static AstExpr *sema_wrap_receiver(SemaContext *ctx, AstExpr *object, AstExprKind kind) {
  AstExpr *wrapper = ast_expr_new(&ctx->comp_unit->arena, kind, object->loc);

  if (kind == AST_EXPR_ADDR_OF) {
    wrapper->expr_addr_of.operand = object;
    wrapper->type = sema_type_addr_of(ctx, wrapper);
  } else {
    wrapper->expr_deref.operand = object;
    wrapper->type = sema_type_deref(ctx, wrapper);
  }

  return wrapper->type == type_error ? NULL : wrapper;
}

// Resolves the callee of `name(...)`; NULL after an error.
static Symbol *sema_call_function(SemaContext *ctx, AstExpr *expr) {
  AstExpr *callee = expr->expr_call.callee;

  const char *callee_name = callee->expr_identifier.name;
  Symbol *func_sym = scope_lookup(ctx, callee_name);

  if (!func_sym) {
    sema_error(ctx, expr->loc, "Undefined function '%s'", callee_name);
    return NULL;
  }

  // The declaration failed, which was reported already
  if (func_sym->kind == SYMBOL_LOCAL_VAR && func_sym->type == type_error) return NULL;

  if (func_sym->kind != SYMBOL_FUNCTION) {

    if (func_sym->loc.offset == NO_LOC.offset) {
      sema_error(ctx, expr->loc, "'%s' is a builtin type, not a function", callee_name);
    } else {
      sema_error(ctx, expr->loc, "'%s' is %s, not a function", callee_name, describe_symbol(func_sym));
      sema_note(ctx, func_sym->loc, "Declared here");
    }

    return NULL;
  }

  if (!sema_resolve_decl(ctx, func_sym->decl)) return NULL;

  return func_sym;
}

// Resolves the callee of `object.name(...)`; the receiver is the object, `&object` or `object.*`, as the method needs.
static Symbol *sema_call_instance_method(SemaContext *ctx, AstExpr *expr, AstExpr **receiver_out) {
  AstExpr *callee = expr->expr_call.callee;
  AstExpr *object = callee->expr_member.object;

  Type *object_type = sema_expr(ctx, object);

  if (object_type == type_error) {
    return NULL;
  }

  Type *owner_type = type_strip_pointer(object_type);

  Symbol *method_sym = sema_find_method(ctx, owner_type, callee->expr_member.member);
  if (!method_sym) {
    return NULL;
  }

  TypeFunction *func_type = &method_sym->type->function;

  if (func_type->param_count == 0) {
    sema_error(ctx,
               callee->expr_member.member.loc,
               "Method '%s' of '%s' does not have a receiver parameter",
               method_sym->name,
               type_display_name(owner_type));
    sema_note(ctx, method_sym->loc, "Declared here");
    return NULL;
  }

  Type *first_param_type = func_type->param_types[0];
  bool takes_address =
    type_is_pointer(first_param_type) && type_equals(first_param_type->pointer.base_type, object_type);

  AstExpr *receiver = NULL;

  if (type_equals(first_param_type, object_type)) {
    receiver = object;
  } else if (takes_address) {
    receiver = sema_wrap_receiver(ctx, object, AST_EXPR_ADDR_OF);
  } else if (type_equals(owner_type, first_param_type)) {
    receiver = sema_wrap_receiver(ctx, object, AST_EXPR_DEREF);
  } else {
    sema_error(ctx,
               callee->expr_member.member.loc,
               "Method '%s' of '%s' has receiver parameter of type '%s', but called on '%s'",
               method_sym->name,
               type_display_name(owner_type),
               type_display_name(first_param_type),
               type_display_name(object_type));
    return NULL;
  }

  if (!receiver) return NULL;

  *receiver_out = receiver;

  return method_sym;
}

// Resolves the callee of any call; NULL after an error.
static Symbol *sema_call_target(SemaContext *ctx, AstExpr *expr, AstExpr **receiver) {
  AstExpr *callee = expr->expr_call.callee;

  switch (callee->kind) {
  case AST_EXPR_IDENTIFIER:
    return sema_call_function(ctx, expr);

  case AST_EXPR_MEMBER: {
    Symbol *type_sym = sema_named_type_sym(ctx, callee->expr_member.object);

    // A static method takes no receiver
    if (type_sym) return sema_find_method(ctx, type_sym->type, callee->expr_member.member);

    return sema_call_instance_method(ctx, expr, receiver);
  }

  default:
    sema_error(ctx, expr->loc, "Function calls must be made to identifiers");
    return NULL;
  }
}

// Gives a call one argument per parameter: the receiver, the written ones, then the missing defaults.
static void sema_complete_call_args(SemaContext *ctx, AstExpr *expr, AstExpr *receiver, const Symbol *func_sym) {
  AstExprCall *call = &expr->expr_call;
  uint32_t param_count = func_sym->type->function.param_count;

  uint32_t receiver_count = receiver ? 1 : 0;
  uint32_t given_count = receiver_count + call->arg_count;
  uint32_t arg_count = given_count > param_count ? given_count : param_count;

  AstExpr **args = arena_alloc(&ctx->comp_unit->arena, sizeof(AstExpr *) * arg_count);

  if (receiver) args[0] = receiver;

  for (uint32_t i = 0; i < call->arg_count; i++) {
    args[receiver_count + i] = call->args[i];
  }

  for (uint32_t i = given_count; i < param_count; i++) {
    args[i] = func_sym->decl->decl_function.params[i].default_value;
  }

  call->args = args;
  call->arg_count = arg_count;
}

// Converts argument `index` to the type of its parameter; false after an error.
static bool sema_call_fixed_arg(SemaContext *ctx, AstExprCall *call, uint32_t index, Type *param_type) {
  AstExpr *arg_expr = call->args[index];
  Type *arg_type = sema_expr_hint(ctx, arg_expr, param_type);

  if (arg_type == type_error) return false;

  if (!type_can_widen_to(arg_type, param_type)) {
    sema_error(ctx,
               arg_expr->loc,
               "Argument %u of function '%s' expects type '%s', but got '%s'",
               index + 1,
               call->symbol->name,
               type_display_name(param_type),
               type_display_name(arg_type));
    return false;
  }

  sema_coerce(ctx, &call->args[index], param_type);
  return true;
}

// Promotes argument `index`, one for the `...` of a variadic callee; false after an error.
static bool sema_call_variadic_arg(SemaContext *ctx, AstExprCall *call, uint32_t index) {
  AstExpr *arg_expr = call->args[index];
  Type *arg_type = sema_expr(ctx, arg_expr);

  if (arg_type == type_error) return false;

  Type *promoted_type = variadic_promoted_type(type_default(arg_type));
  if (!promoted_type) {
    sema_error(ctx, arg_expr->loc, "Cannot pass '%s' as a variadic argument", type_display_name(arg_type));
    return false;
  }

  sema_coerce(ctx, &call->args[index], promoted_type);
  return true;
}

static Type *sema_expr_call(SemaContext *ctx, AstExpr *expr) {
  AstExprCall *call = &expr->expr_call;

  AstExpr *receiver = NULL;
  Symbol *func_sym = sema_call_target(ctx, expr, &receiver);
  if (!func_sym) {
    sema_call_args(ctx, expr);
    return type_error;
  }

  call->symbol = func_sym;

  TypeFunction *func_type = &func_sym->type->function;
  bool is_variadic = func_type->is_variadic;

  // The receiver fills the first parameter, so the written arguments are matched against the ones after it
  uint32_t receiver_count = receiver ? 1 : 0;
  assert(func_type->param_count >= receiver_count && "sema_expr_call: a receiver needs a first parameter");

  Type **param_types = func_type->param_types + receiver_count;
  uint32_t param_count = func_type->param_count - receiver_count;
  uint32_t required_count = func_type->required_count > receiver_count ? func_type->required_count - receiver_count : 0;
  uint32_t arg_count = call->arg_count;

  bool too_few = arg_count < required_count;
  bool too_many = !is_variadic && arg_count > param_count;

  if (too_few || too_many) {
    bool exact = !is_variadic && required_count == param_count;
    const char *bound = exact ? "" : too_few ? "at least " : "at most ";

    sema_error(ctx,
               expr->loc,
               "Function '%s' expects %s%u arguments, but got %u",
               func_sym->name,
               bound,
               too_few ? required_count : param_count,
               arg_count);
    sema_note(ctx, func_sym->loc, "Declared here");

    sema_call_args(ctx, expr);
    return type_error;
  }

  bool args_ok = true;

  for (uint32_t i = 0; i < arg_count; i++) {
    args_ok &=
      i < param_count ? sema_call_fixed_arg(ctx, call, i, param_types[i]) : sema_call_variadic_arg(ctx, call, i);
  }

  if (!args_ok) {
    return type_error;
  }

  sema_complete_call_args(ctx, expr, receiver, func_sym);

  return func_type->return_type;
}

static Type *sema_expr_unary(SemaContext *ctx, AstExpr *expr) {
  Type *type = sema_expr(ctx, expr->expr_unary.operand);

  if (type == type_error) return type_error;

  switch (expr->expr_unary.op) {
  case UNOP_NEGATE:
    if (type_is_numeric(type)) return type;
    sema_error(ctx, expr->loc, "Unary '-' operator requires a numeric type, got '%s'", type_display_name(type));
    return type_error;

  case UNOP_NOT:
    if (type_is_bool(type)) return type;
    sema_error(ctx, expr->loc, "Unary '!' operator requires 'bool' type, got '%s'", type_display_name(type));
    return type_error;

  case UNOP_BIT_NOT:
    if (type_is_integer(type)) return type;
    sema_error(ctx, expr->loc, "Unary '~' operator requires an integer type, got '%s'", type_display_name(type));
    return type_error;
  }

  UNREACHABLE("sema_expr_unary: unhandled operator");
}

// Types `ptr + int`, `int + ptr`, `ptr - int` (the pointer type) and `ptr - ptr` (i64, counted in elements).
static Type *sema_pointer_arithmetic(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  AstExprBinary *binary = &expr->expr_binary;

  BinaryOp op = binary->op;
  bool left_is_ptr = type_is_raw_pointer(left_type);
  bool right_is_ptr = type_is_raw_pointer(right_type);

  if (op != BINOP_ADD && op != BINOP_SUB) {
    sema_error(ctx, expr->loc, "Pointer arithmetic only supports + and -");
    return type_error;
  }

  Type *ptr_type = left_is_ptr ? left_type : right_type;
  if (!type_has_storage(ptr_type->pointer.base_type)) {
    sema_error(
      ctx, expr->loc, "Cannot do arithmetic on a pointer to '%s'", type_display_name(ptr_type->pointer.base_type));
    return type_error;
  }

  if (left_is_ptr && right_is_ptr) {
    if (op == BINOP_ADD) {
      sema_error(ctx, expr->loc, "Cannot add two pointers");
      return type_error;
    }

    if (!type_equals(left_type, right_type)) {
      sema_error(
        ctx, expr->loc, "Cannot subtract '%s' from '%s'", type_display_name(right_type), type_display_name(left_type));
      return type_error;
    }

    return type_i64;
  }

  if (right_is_ptr && op == BINOP_SUB) {
    sema_error(ctx, expr->loc, "Cannot subtract a pointer from '%s'", type_display_name(left_type));
    return type_error;
  }

  Type *offset_type = left_is_ptr ? right_type : left_type;
  if (!type_is_integer(offset_type)) {
    sema_error(ctx, expr->loc, "Pointer arithmetic needs an integer offset, got '%s'", type_display_name(offset_type));
    return type_error;
  }

  sema_coerce(ctx, left_is_ptr ? &binary->right : &binary->left, type_i64);

  return ptr_type;
}

// Reports an integer division by a constant zero.
static bool sema_check_divisor(SemaContext *ctx, BinaryOp op, AstExpr *right) {
  int64_t divisor;
  if ((op != BINOP_DIV && op != BINOP_MOD) || !sema_int_literal(right, &divisor) || divisor != 0) return true;

  sema_error(ctx, right->loc, "Division by zero");
  return false;
}

// Converts both operands to `common_type`, which is also the type of the result.
static Type *sema_numeric_result(SemaContext *ctx, AstExpr *expr, Type *common_type) {
  AstExprBinary *binary = &expr->expr_binary;

  // Float division by zero is defined, so only integers are checked
  if (!type_is_float(common_type) && !sema_check_divisor(ctx, binary->op, binary->right)) return type_error;

  // Untyped operands stay untyped so a later consumer can pick the concrete type.
  if (!type_is_untyped(common_type)) {
    sema_coerce(ctx, &binary->left, common_type);
    sema_coerce(ctx, &binary->right, common_type);
  }

  return common_type;
}

static Type *sema_binary_arithmetic(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  if (type_is_raw_pointer(left_type) || type_is_raw_pointer(right_type)) {
    return sema_pointer_arithmetic(ctx, expr, left_type, right_type);
  }

  if (!type_is_numeric(left_type) || !type_is_numeric(right_type)) {
    sema_error(ctx,
               expr->loc,
               "Arithmetic operators require numeric operands, got '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  Type *common_type = type_common(left_type, right_type);
  if (!common_type) {
    sema_error(ctx,
               expr->loc,
               "Incompatible types for arithmetic (got '%s' and '%s')",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  return sema_numeric_result(ctx, expr, common_type);
}

// Converts both operands to `common_type`; the result is a bool.
static Type *sema_comparison_result(SemaContext *ctx, AstExpr *expr, Type *common_type) {
  AstExprBinary *binary = &expr->expr_binary;

  sema_coerce(ctx, &binary->left, type_default(common_type));
  sema_coerce(ctx, &binary->right, type_default(common_type));

  return type_bool;
}

static Type *sema_binary_equality(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  if (!type_is_comparable(left_type) || !type_is_comparable(right_type)) {
    Type *bad_type = type_is_comparable(left_type) ? right_type : left_type;
    sema_error(ctx, expr->loc, "Type '%s' cannot be compared for equality", type_display_name(bad_type));
    return type_error;
  }

  Type *common_type = type_common(left_type, right_type);
  if (!common_type) {
    sema_error(ctx,
               expr->loc,
               "Incompatible types for equality: '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  return sema_comparison_result(ctx, expr, common_type);
}

static Type *sema_binary_ordering(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  if (!type_is_orderable(left_type) || !type_is_orderable(right_type)) {
    sema_error(ctx,
               expr->loc,
               "Comparisons require ordered types, got '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  Type *common_type = type_common(left_type, right_type);
  if (!common_type) {
    sema_error(
      ctx, expr->loc, "Cannot compare '%s' with '%s'", type_display_name(left_type), type_display_name(right_type));
    return type_error;
  }

  return sema_comparison_result(ctx, expr, common_type);
}

static Type *sema_binary_integer(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  if (!type_is_integer(left_type) || !type_is_integer(right_type)) {
    sema_error(ctx,
               expr->loc,
               "Operator requires integer operands, got '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  Type *common_type = type_common(left_type, right_type);
  if (!common_type) {
    sema_error(ctx,
               expr->loc,
               "Incompatible types for integer operation: '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  return sema_numeric_result(ctx, expr, common_type);
}

// The result has the type of the left operand; the count can be any integer.
static Type *sema_binary_shift(SemaContext *ctx, AstExpr *expr, Type *left_type, Type *right_type) {
  if (!type_is_integer(left_type) || !type_is_integer(right_type)) {
    sema_error(ctx,
               expr->loc,
               "Shift operators require integer operands, got '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  return left_type;
}

static Type *sema_expr_binary(SemaContext *ctx, AstExpr *expr) {
  AstExprBinary *binary = &expr->expr_binary;

  Type *left_type = sema_expr(ctx, binary->left);
  Type *right_type = sema_expr(ctx, binary->right);

  if (left_type == type_error || right_type == type_error) {
    return type_error;
  }

  switch (binary->op) {
  case BINOP_ADD:
  case BINOP_SUB:
  case BINOP_MUL:
  case BINOP_DIV:
    return sema_binary_arithmetic(ctx, expr, left_type, right_type);

  case BINOP_EQ:
  case BINOP_NOT_EQ:
    return sema_binary_equality(ctx, expr, left_type, right_type);

  case BINOP_LESS:
  case BINOP_GREATER:
  case BINOP_LESS_EQ:
  case BINOP_GREATER_EQ:
    return sema_binary_ordering(ctx, expr, left_type, right_type);

  case BINOP_MOD:
  case BINOP_BIT_OR:
  case BINOP_BIT_XOR:
  case BINOP_BIT_AND:
    return sema_binary_integer(ctx, expr, left_type, right_type);

  case BINOP_SHL:
  case BINOP_SHR:
    return sema_binary_shift(ctx, expr, left_type, right_type);
  }

  sema_error(ctx, expr->loc, "Unknown binary operator");
  return type_error;
}

static Type *sema_expr_logical(SemaContext *ctx, AstExpr *expr) {
  AstExprLogical *logical = &expr->expr_logical;

  Type *left_type = sema_expr(ctx, logical->left);
  Type *right_type = sema_expr(ctx, logical->right);

  if (left_type == type_error || right_type == type_error) {
    return type_error;
  }

  if (!type_is_bool(left_type) || !type_is_bool(right_type)) {
    sema_error(ctx,
               expr->loc,
               "Logical operators require 'bool' operands, got '%s' and '%s'",
               type_display_name(left_type),
               type_display_name(right_type));
    return type_error;
  }

  return type_bool;
}

static Type *sema_expr_cast(SemaContext *ctx, AstExpr *expr) {
  AstExprCast *cast = &expr->expr_cast;

  assert(!cast->implicit && "sema_coerce types implicit casts, and nothing is analysed twice");
  assert(cast->target_type && "Missing cast target");

  AstExpr *operand = cast->operand;
  Type *from_type = sema_expr(ctx, operand);
  Type *to_type = sema_type(ctx, cast->target_type);

  if (from_type == type_error || to_type == type_error) {
    return to_type;
  }

  bool from_is_value = type_is_numeric(from_type) || from_type == type_bool;

  if (from_is_value && type_is_numeric(to_type)) {
    if (type_is_untyped(from_type)) {
      bool takes_target = type_can_widen_to(from_type, to_type) &&
                          !(type_is_float(to_type) && from_type == type_untyped_int && sema_has_runtime_shift(operand));
      sema_concretize(ctx, operand, takes_target ? to_type : type_default(from_type));
    }
    return to_type;
  }

  bool from_is_ptr = type_is_any_pointer(from_type);
  bool to_is_ptr = type_is_any_pointer(to_type);

  if (from_type == type_null && to_is_ptr) {
    sema_concretize(ctx, operand, to_type);
    return to_type;
  }

  if ((from_is_ptr && (to_is_ptr || type_can_hold_address(to_type))) ||
      (to_is_ptr && type_can_hold_address(from_type))) {
    return to_type;
  }

  if (type_is_array(from_type) && type_is_slice(to_type) && type_can_widen_to(from_type, to_type)) {
    return to_type;
  }

  if (type_equals(from_type, to_type) && from_type != type_void) {
    return to_type;
  }

  bool from_is_enum = type_is_enum(from_type);
  bool to_is_enum = type_is_enum(to_type);

  if (to_is_enum && type_is_integer(from_type)) {
    sema_concretize(ctx, operand, to_type->enumeration.base_type);
    return to_type;
  }

  if (from_is_enum && type_is_integer(to_type)) {
    return to_type;
  }

  if (to_type == type_bool && type_is_numeric(from_type)) {
    sema_error(ctx, expr->loc, "Cannot cast from '%s' to 'bool'. Use x != 0", type_display_name(from_type));
    return type_error;
  }

  sema_error(ctx, expr->loc, "Cannot cast from '%s' to '%s'", type_display_name(from_type), type_display_name(to_type));
  return type_error;
}

static Type *sema_expr_sizeof(SemaContext *ctx, AstExpr *expr) {
  Type *type = sema_type(ctx, expr->expr_sizeof.type);
  if (type == type_error) {
    return type_error;
  }

  if (!type_has_storage(type)) {
    sema_error(ctx, expr->loc, "Cannot take the size of '%s'", type_display_name(type));
    return type_error;
  }

  AstExprLiteral size = {.kind = AST_LITERAL_INT, .int_value.magnitude = type_size(type)};
  sema_set_constant(ctx, expr, size);

  return type_untyped_int;
}

// Types `target op= value`; the result stays in the type of the target.
static Type *sema_compound_assign(SemaContext *ctx, AstExpr *expr, Type *target_type, Type *value_type) {
  AstExprAssign *assign = &expr->expr_assign;

  BinaryOp op = assign->compound_op;
  bool is_additive = op == BINOP_ADD || op == BINOP_SUB;
  bool is_shift = op == BINOP_SHL || op == BINOP_SHR;
  bool needs_integer = op == BINOP_MOD || op == BINOP_BIT_AND || op == BINOP_BIT_OR || op == BINOP_BIT_XOR;

  Type *operand_type = target_type;
  bool valid;

  if (is_additive && type_is_raw_pointer(target_type)) {
    valid = type_has_storage(target_type->pointer.base_type) && type_is_integer(value_type);
    operand_type = type_i64;
  } else if (is_shift) {
    valid = type_is_integer(target_type) && type_is_integer(value_type);
    operand_type = type_default(value_type);
  } else {
    bool target_fits = needs_integer ? type_is_integer(target_type) : type_is_numeric(target_type);
    valid = target_fits && type_can_widen_to(value_type, target_type);
  }

  if (!valid) {
    sema_error(ctx,
               expr->loc,
               "Invalid compound assignment of '%s' to '%s'",
               type_display_name(value_type),
               type_display_name(target_type));
    return type_error;
  }

  if (!type_is_float(target_type) && !sema_check_divisor(ctx, op, assign->value)) return type_error;

  sema_coerce(ctx, &assign->value, operand_type);

  return target_type;
}

static Type *sema_expr_assign(SemaContext *ctx, AstExpr *expr) {
  AstExprAssign *assign = &expr->expr_assign;

  AstExpr *target = assign->target;

  if (is_composite_literal(target)) {
    sema_expr(ctx, assign->value);
    sema_error(ctx, expr->loc, "Invalid assignment target: %s cannot be assigned to", describe_expr(target));
    return type_error;
  }

  if (target->kind == AST_EXPR_IDENTIFIER) {
    Symbol *sym = scope_lookup(ctx, target->expr_identifier.name);

    if (sym && sym->kind != SYMBOL_LOCAL_VAR && sym->kind != SYMBOL_GLOBAL_VAR) {
      sema_expr(ctx, assign->value);
      sema_error(ctx,
                 expr->loc,
                 "Invalid assignment target: '%s' is %s, not a variable",
                 target->expr_identifier.name,
                 describe_symbol(sym));
      return type_error;
    }
  }

  Type *target_type = sema_expr(ctx, target);
  Type *value_type = sema_expr_hint(ctx, assign->value, target_type);

  if (target_type == type_error) return type_error;

  if (!is_lvalue(target)) {
    sema_error(ctx, expr->loc, "Invalid assignment target: %s cannot be assigned to", describe_expr(target));
    return type_error;
  }

  if (target->kind == AST_EXPR_IDENTIFIER && target->expr_identifier.symbol->is_const) {
    sema_error(ctx, expr->loc, "Cannot assign to constant '%s'", target->expr_identifier.name);
    sema_note(ctx, target->expr_identifier.symbol->loc, "Declared here");
    return type_error;
  }

  if (value_type == type_error) return type_error;

  if (assign->is_compound) {
    return sema_compound_assign(ctx, expr, target_type, value_type);
  }

  if (!type_can_widen_to(value_type, target_type)) {
    sema_error(ctx,
               assign->value->loc,
               "Cannot assign '%s' to '%s'",
               type_display_name(value_type),
               type_display_name(target_type));
    return type_error;
  }

  sema_coerce(ctx, &assign->value, target_type);

  return target_type;
}

// Records and returns the type of an expression. `hint`, for array and struct literals, is its target type or NULL.
Type *sema_expr_hint(SemaContext *ctx, AstExpr *expr, Type *hint) {
  assert(expr && "sema_expr_hint called without an expression");

  Type *result_type = NULL;

  switch (expr->kind) {
  case AST_EXPR_LITERAL:
    result_type = sema_expr_literal(ctx, expr);
    break;

  case AST_EXPR_IDENTIFIER:
    result_type = sema_expr_identifier(ctx, expr);
    break;

  case AST_EXPR_ARRAY_LITERAL:
    result_type = sema_expr_array_literal(ctx, expr, hint);
    break;

  case AST_EXPR_STRUCT_LITERAL:
    result_type = sema_expr_struct_literal(ctx, expr, hint);
    break;

  case AST_EXPR_ADDR_OF:
    result_type = sema_expr_addr_of(ctx, expr);
    break;

  case AST_EXPR_DEREF:
    result_type = sema_expr_deref(ctx, expr);
    break;

  case AST_EXPR_SUBSCRIPT:
    result_type = sema_expr_subscript(ctx, expr);
    break;

  case AST_EXPR_SLICE:
    result_type = sema_expr_slice(ctx, expr);
    break;

  case AST_EXPR_MEMBER:
    result_type = sema_expr_member(ctx, expr);
    break;

  case AST_EXPR_CALL:
    result_type = sema_expr_call(ctx, expr);
    break;

  case AST_EXPR_UNARY:
    result_type = sema_expr_unary(ctx, expr);
    break;

  case AST_EXPR_BINARY:
    result_type = sema_expr_binary(ctx, expr);
    break;

  case AST_EXPR_LOGICAL:
    result_type = sema_expr_logical(ctx, expr);
    break;

  case AST_EXPR_CAST:
    result_type = sema_expr_cast(ctx, expr);
    break;

  case AST_EXPR_SIZEOF:
    result_type = sema_expr_sizeof(ctx, expr);
    break;

  case AST_EXPR_ASSIGN:
    result_type = sema_expr_assign(ctx, expr);
    break;

  case AST_EXPR_INVALID:
    expr->type = type_error;
    return type_error;
  }

  assert(result_type && "every expression kind produces a type");

  expr->type = result_type;

  if (result_type != type_error) {
    sema_fold_constant(ctx, expr);
  }

  return result_type;
}

Type *sema_expr(SemaContext *ctx, AstExpr *expr) {
  return sema_expr_hint(ctx, expr, NULL);
}

// Variable types

// Whether `ast_type` is `[_]T`, whose length comes from the initializer.
static bool sema_is_inferred_array(const AstType *ast_type) {
  return ast_type && ast_type->kind == AST_TYPE_ARRAY && !ast_type->type_array.length_expr;
}

// Resolves `[_]T` with the length of the initializer, which is analysed here too.
static Type *sema_inferred_array_type(SemaContext *ctx, AstType *ast_type, AstExpr *init) {
  if (!init) {
    sema_error(ctx, ast_type->loc, "Array with inferred length '[_]' must have an initializer");
    return type_error;
  }

  Type *elem_type = sema_type(ctx, ast_type->type_array.elem_type);
  Type *array_type = NULL;

  // A literal knows its length before it is analysed, so it gets the full type as its hint
  if (init->kind == AST_EXPR_ARRAY_LITERAL) {
    int64_t length = sema_array_literal_length(ctx, init);
    if (length < 0) return type_error;

    array_type = sema_array_of(ctx, init->loc, elem_type, length);
  } else if (elem_type == type_error) {
    array_type = type_error;
  }

  Type *init_type = sema_expr_hint(ctx, init, array_type);

  if (array_type) {
    return array_type;
  }

  if (init_type == type_error) {
    return type_error;
  }

  if (!type_is_array(init_type)) {
    sema_error(ctx, init->loc, "Cannot initialize array with non-array type '%s'", type_display_name(init_type));
    return type_error;
  }

  return sema_array_of(ctx, init->loc, elem_type, init_type->array.length);
}

// Records the value of a scalar constant, which replaces it wherever it is used.
static void sema_set_constant_value(Symbol *var_sym, const AstExpr *init) {
  if (!var_sym->is_const || init->type == type_undef) return;

  Type *type = var_sym->type;
  if (type_is_untyped(type) || type_is_numeric(type) || type_is_bool(type) || type_is_enum(type)) {
    var_sym->constant = init->constant;
  }
}

// Statement semantic analysis functions

// Unlike `sema_stmt_block`, opens no scope.
static void sema_block_stmts(SemaContext *ctx, AstStmt *stmt) {
  assert(stmt->kind == AST_STMT_BLOCK && "sema_block_stmts: statement is not a block");

  AstStmtBlock *block_stmt = &stmt->stmt_block;

  for (uint32_t i = 0; i < block_stmt->stmt_count; i++) {
    sema_stmt(ctx, block_stmt->stmts[i]);
  }
}

static void sema_stmt_block(SemaContext *ctx, AstStmt *stmt) {
  uint32_t outer_start = scope_enter(ctx);

  sema_block_stmts(ctx, stmt);

  scope_exit(ctx, outer_start);
}

static void sema_stmt_expression(SemaContext *ctx, AstStmt *stmt) {
  Type *type = sema_expr(ctx, stmt->stmt_expression.expression);

  if (type == type_undef) {
    sema_error(ctx, stmt->loc, "'undef' can only initialize a variable");
  }
}

// Resolves the annotation, NULL if none, and analyses the initializer against it.
static Type *sema_local_var_type(SemaContext *ctx, AstStmt *stmt) {
  AstStmtLocalVar *local_var_stmt = &stmt->stmt_local_var;

  AstType *declared_ast_type = local_var_stmt->type;
  AstExpr *init = local_var_stmt->init;

  if (sema_is_inferred_array(declared_ast_type)) {
    return sema_inferred_array_type(ctx, declared_ast_type, init);
  }

  Type *expected_type = declared_ast_type ? sema_type(ctx, declared_ast_type) : NULL;

  if (init) {
    sema_expr_hint(ctx, init, expected_type);
  }

  return expected_type;
}

// The type of a variable, with its initializer converted to it; type_error after an error.
static Type *sema_local_var_storage_type(SemaContext *ctx, AstStmt *stmt, Type *expected_type) {
  AstStmtLocalVar *local_var_stmt = &stmt->stmt_local_var;

  const char *noun = variable_noun(local_var_stmt->is_const);
  const char *name = local_var_stmt->name.text;

  Type *init_type = local_var_stmt->init ? local_var_stmt->init->type : NULL;

  if (local_var_stmt->is_undef && !expected_type) {
    sema_error(ctx, local_var_stmt->name.loc, "Cannot infer type of %s '%s' from an undefined initializer", noun, name);
    return type_error;
  }

  Type *var_type = expected_type ? expected_type : type_default(init_type);
  assert(var_type && "the parser requires a type annotation or an initializer");

  var_type = sema_require_storage(ctx, local_var_stmt->name.loc, noun, name, var_type);

  if (local_var_stmt->is_undef) {
    if (local_var_stmt->is_const && var_type != type_error) {
      sema_error(ctx, local_var_stmt->name.loc, "Constant '%s' must be initialized", name);
    }
  } else if (init_type) {
    if (expected_type && !type_can_widen_to(init_type, var_type)) {
      sema_error(ctx,
                 local_var_stmt->init->loc,
                 "Cannot implicitly convert '%s' to '%s'",
                 type_display_name(init_type),
                 type_display_name(var_type));
      return type_error;
    }

    sema_coerce(ctx, &local_var_stmt->init, var_type);
  }

  return var_type;
}

// An unannotated constant keeps an untyped type, so it adapts to each use like a literal.
static void sema_stmt_local_var(SemaContext *ctx, AstStmt *stmt) {
  AstStmtLocalVar *local_var_stmt = &stmt->stmt_local_var;

  Type *expected_type = sema_local_var_type(ctx, stmt);
  AstExpr *init = local_var_stmt->init;

  bool is_const = local_var_stmt->is_const;
  local_var_stmt->is_undef = init && init->type == type_undef;

  bool is_untyped =
    is_const && !local_var_stmt->type && !local_var_stmt->is_undef && init->constant && type_is_untyped(init->type);

  Type *var_type = is_untyped ? init->type : sema_local_var_storage_type(ctx, stmt, expected_type);

  local_var_stmt->symbol = sema_declare_local(ctx, local_var_stmt->name.text, var_type, local_var_stmt->name.loc);
  if (!local_var_stmt->symbol) return;

  local_var_stmt->symbol->is_const = is_const;

  // The conversion to the type of the variable may have replaced the initializer
  if (local_var_stmt->init) sema_set_constant_value(local_var_stmt->symbol, local_var_stmt->init);
}

static void sema_stmt_return(SemaContext *ctx, AstStmt *stmt) {
  AstStmtReturn *return_stmt = &stmt->stmt_return;

  if (ctx->in_defer) {
    sema_error(ctx, stmt->loc, "'return' statement not allowed in a 'defer' block");
    return;
  }

  Type *expected_type = ctx->current_function->symbol->type->function.return_type;
  Type *actual_type = type_void;

  if (return_stmt->value) {
    actual_type = sema_expr_hint(ctx, return_stmt->value, expected_type);
  }

  if (!type_can_widen_to(actual_type, expected_type)) {
    sema_error(ctx,
               return_stmt->value ? return_stmt->value->loc : stmt->loc,
               "Function '%s' expects return type '%s', but got incompatible '%s'",
               ctx->current_function->name.text,
               type_display_name(expected_type),
               type_display_name(actual_type));
    return;
  }

  if (return_stmt->value) {
    sema_coerce(ctx, &return_stmt->value, expected_type);
  }
}

static void sema_stmt_break(SemaContext *ctx, AstStmt *stmt) {
  if (ctx->loop_depth == 0) {
    const char *reason = ctx->in_defer ? "cannot leave a 'defer' block" : "not within a loop";
    sema_error(ctx, stmt->loc, "'break' statement %s", reason);
  }
}

static void sema_stmt_continue(SemaContext *ctx, AstStmt *stmt) {
  if (ctx->loop_depth == 0) {
    const char *reason = ctx->in_defer ? "cannot leave a 'defer' block" : "not within a loop";
    sema_error(ctx, stmt->loc, "'continue' statement %s", reason);
  }
}

static void sema_stmt_defer(SemaContext *ctx, AstStmt *stmt) {
  AstStmtDefer *defer_stmt = &stmt->stmt_defer;

  bool prev_in_defer = ctx->in_defer;
  ctx->in_defer = true;

  uint32_t loop_depth = ctx->loop_depth;
  ctx->loop_depth = 0;

  sema_stmt(ctx, defer_stmt->body);

  ctx->in_defer = prev_in_defer;
  ctx->loop_depth = loop_depth;
}

static void sema_condition(SemaContext *ctx, AstExpr *condition, const char *keyword) {
  Type *type = sema_expr(ctx, condition);

  if (type != type_bool && type != type_error) {
    sema_error(
      ctx, condition->loc, "Condition in '%s' must be of type 'bool', got '%s'", keyword, type_display_name(type));
  }
}

static void sema_stmt_if(SemaContext *ctx, AstStmt *stmt) {
  AstStmtIf *if_stmt = &stmt->stmt_if;

  sema_condition(ctx, if_stmt->condition, "if");

  sema_stmt(ctx, if_stmt->then_branch);
  if (if_stmt->else_branch) {
    sema_stmt(ctx, if_stmt->else_branch);
  }
}

static void sema_stmt_while(SemaContext *ctx, AstStmt *stmt) {
  AstStmtWhile *while_stmt = &stmt->stmt_while;

  sema_condition(ctx, while_stmt->condition, "while");

  ctx->loop_depth++;
  sema_stmt(ctx, while_stmt->body);
  ctx->loop_depth--;
}

// Returns the type of the loop variable, `type_error` if the range is invalid.
static Type *sema_for_range(SemaContext *ctx, AstStmt *stmt) {
  AstStmtFor *for_stmt = &stmt->stmt_for;

  Type *start_type = sema_expr(ctx, for_stmt->start);
  Type *end_type = sema_expr(ctx, for_stmt->end);

  Type *index_type = type_common(start_type, end_type);
  if (index_type && type_is_integer(index_type)) {
    index_type = type_default(index_type);
  } else {
    sema_error(ctx,
               for_stmt->start->loc,
               "A 'for' range needs integers of compatible types, got '%s' and '%s'",
               type_display_name(start_type),
               type_display_name(end_type));
    index_type = type_error;
  }

  sema_coerce(ctx, &for_stmt->start, index_type);
  sema_coerce(ctx, &for_stmt->end, index_type);
  return index_type;
}

// Returns the element type and turns an array into a slice; `type_error` if it cannot be iterated over.
static Type *sema_for_iterable(SemaContext *ctx, AstStmt *stmt) {
  AstStmtFor *for_stmt = &stmt->stmt_for;

  Type *type = sema_expr(ctx, for_stmt->iterable);
  if (!type_is_iterable(type)) {
    if (type != type_error) {
      sema_error(
        ctx, for_stmt->iterable->loc, "Cannot iterate over '%s', which is not iterable", type_display_name(type));
    }
    return type_error;
  }

  if (for_stmt->by_ref && type_is_array(type) && !is_lvalue(for_stmt->iterable)) {
    sema_error(ctx, for_stmt->iterable->loc, "Cannot take element addresses of a temporary array");
    return type_error;
  }

  Type *elem_type = type_elem(type);
  if (type_is_array(type)) sema_coerce(ctx, &for_stmt->iterable, type_slice_of(ctx->comp_unit, elem_type));

  return for_stmt->by_ref ? type_pointer_to(ctx->comp_unit, elem_type) : elem_type;
}

static void sema_stmt_for(SemaContext *ctx, AstStmt *stmt) {
  AstStmtFor *for_stmt = &stmt->stmt_for;

  Type *var_type = for_stmt->iterable ? sema_for_iterable(ctx, stmt) : sema_for_range(ctx, stmt);

  uint32_t outer_start = scope_enter(ctx);

  for_stmt->var_symbol = sema_declare_local(ctx, for_stmt->var.text, var_type, for_stmt->var.loc);
  if (for_stmt->var_symbol) for_stmt->var_symbol->is_const = true;

  if (for_stmt->index.text) {
    for_stmt->index_symbol = sema_declare_local(ctx, for_stmt->index.text, type_i64, for_stmt->index.loc);
    if (for_stmt->index_symbol) for_stmt->index_symbol->is_const = true;
  }

  ctx->loop_depth++;
  sema_stmt(ctx, for_stmt->body);
  ctx->loop_depth--;

  scope_exit(ctx, outer_start);
}

// The first case pattern with the same value as `value`, or NULL.
static const AstExpr *sema_find_pattern(const AstStmtMatch *match_stmt, const AstExpr *value) {
  for (uint32_t i = 0; i < match_stmt->case_count; i++) {
    const AstStmtMatchCase *match_case = &match_stmt->cases[i];

    for (uint32_t j = 0; j < match_case->pattern_count; j++) {
      if (sema_int_constants_equal(match_case->patterns[j], value)) {
        return match_case->patterns[j];
      }
    }
  }

  return NULL;
}

// Reports `pattern` if an earlier one has the same value.
static void sema_check_duplicate_pattern(SemaContext *ctx, const AstStmtMatch *match_stmt, const AstExpr *pattern) {
  const AstExpr *first = sema_find_pattern(match_stmt, pattern);
  if (!first || first == pattern) return;

  sema_error(ctx, pattern->loc, "Duplicate match case");
  sema_note(ctx, first->loc, "Previous case is here");
}

// Types a case pattern, converts it to `value_type` and checks it is not a duplicate.
static void sema_match_pattern(SemaContext *ctx, AstStmtMatch *match_stmt, AstExpr **slot, Type *value_type) {
  AstExpr *pattern = *slot;

  Type *pattern_type = sema_expr_hint(ctx, pattern, value_type);
  if (pattern_type == type_error) return;

  if (!type_can_widen_to(pattern_type, value_type)) {
    sema_error(ctx,
               pattern->loc,
               "Match case pattern must be '%s', got '%s'",
               type_display_name(value_type),
               type_display_name(pattern_type));

    pattern->constant = NULL;
    return;
  }

  if (!pattern->constant) {
    sema_error(ctx, pattern->loc, "Match case pattern must be a constant expression");
    return;
  }

  sema_coerce(ctx, slot, value_type);
  sema_check_duplicate_pattern(ctx, match_stmt, *slot);
}

// Whether every variant of the enum has a case.
static bool sema_match_covers_enum(const AstStmtMatch *match_stmt, const TypeEnum *enumeration) {
  for (uint32_t i = 0; i < enumeration->variant_count; i++) {
    const AstExpr *value = enumeration->variants[i].value;
    if (!value || !sema_find_pattern(match_stmt, value)) return false;
  }

  return true;
}

static void sema_stmt_match(SemaContext *ctx, AstStmt *stmt) {
  AstStmtMatch *match_stmt = &stmt->stmt_match;

  Type *value_type = sema_expr(ctx, match_stmt->value);

  if (type_is_untyped(value_type)) {
    value_type = type_default(value_type);
    sema_concretize(ctx, match_stmt->value, value_type);
  }

  if (value_type != type_error && !type_is_integer(value_type) && !type_is_enum(value_type)) {
    sema_error(ctx,
               match_stmt->value->loc,
               "Match value must be an integer or an enum, got '%s'",
               type_display_name(value_type));
    value_type = type_error;
  }

  for (uint32_t i = 0; i < match_stmt->case_count; i++) {
    AstStmtMatchCase *match_case = &match_stmt->cases[i];

    for (uint32_t j = 0; j < match_case->pattern_count; j++) {
      sema_match_pattern(ctx, match_stmt, &match_case->patterns[j], value_type);
    }

    sema_stmt(ctx, match_case->body);
  }

  if (match_stmt->default_body) {
    sema_stmt(ctx, match_stmt->default_body);
  }

  match_stmt->is_exhaustive = type_is_enum(value_type) && sema_match_covers_enum(match_stmt, &value_type->enumeration);
}

void sema_stmt(SemaContext *ctx, AstStmt *stmt) {
  assert(ctx->current_function && "statements only appear inside functions");

  switch (stmt->kind) {
  case AST_STMT_BLOCK:
    return sema_stmt_block(ctx, stmt);
  case AST_STMT_EXPRESSION:
    return sema_stmt_expression(ctx, stmt);
  case AST_STMT_LOCAL_VAR:
    return sema_stmt_local_var(ctx, stmt);

  case AST_STMT_RETURN:
    return sema_stmt_return(ctx, stmt);
  case AST_STMT_BREAK:
    return sema_stmt_break(ctx, stmt);
  case AST_STMT_CONTINUE:
    return sema_stmt_continue(ctx, stmt);
  case AST_STMT_DEFER:
    return sema_stmt_defer(ctx, stmt);

  case AST_STMT_IF:
    return sema_stmt_if(ctx, stmt);
  case AST_STMT_WHILE:
    return sema_stmt_while(ctx, stmt);
  case AST_STMT_FOR:
    return sema_stmt_for(ctx, stmt);
  case AST_STMT_MATCH:
    return sema_stmt_match(ctx, stmt);

  case AST_STMT_INVALID:
    return sema_error(ctx, stmt->loc, "Invalid statement");
  }

  sema_error(ctx, stmt->loc, "Unknown statement type");
}

// Declaration semantic analysis functions

// Declarations are analysed in five stages: declare names them, resolve works out types, layouts and constants,
// defaults types field and parameter defaults, check analyses bodies, and complete fills in struct literals.

// Declare: names

// Declares a top-level name. A redeclaration gets a symbol that is in no scope, so it can still be analysed.
static Symbol *sema_declare(SemaContext *ctx, AstDecl *decl, const char *name, SymbolKind kind, Type *type) {
  Symbol *sym = scope_insert(ctx, name, kind, type, decl->name.loc);
  if (!sym) {
    sema_error_redeclaration(ctx, decl->name.loc, scope_lookup_current(ctx, name));
    sym = symbol_new(ctx, name, kind, type, decl->name.loc);
  }

  sym->decl = decl;
  decl->symbol = sym;

  return sym;
}

// Declares a struct with an empty type, which other types can refer to before `sema_resolve_struct` fills it in.
static void sema_declare_struct(SemaContext *ctx, AstDecl *decl) {
  Type *struct_type = arena_alloc(&ctx->comp_unit->arena, sizeof(Type));
  *struct_type = (Type){
    .kind = TYPE_KIND_STRUCT,
    .name = decl->name.text,
    .structure = {.decl = decl},
  };

  sema_declare(ctx, decl, decl->name.text, SYMBOL_TYPE, struct_type);
}

// The global has the error type until it is resolved.
static void sema_declare_enum(SemaContext *ctx, AstDecl *decl) {
  Type *enum_type = arena_alloc(&ctx->comp_unit->arena, sizeof(Type));
  *enum_type = (Type){
    .kind = TYPE_KIND_ENUM,
    .name = decl->name.text,
    .size = type_size(type_i32),
    .alignment = type_alignment(type_i32),
    .enumeration = {.base_type = type_i32},
  };

  sema_declare(ctx, decl, decl->name.text, SYMBOL_TYPE, enum_type);
}

static void sema_declare_global_var(SemaContext *ctx, AstDecl *decl) {
  AstDeclGlobalVar *var_decl = &decl->decl_global_var;

  Symbol *var_sym = sema_declare(ctx, decl, decl->name.text, SYMBOL_GLOBAL_VAR, type_error);
  var_sym->is_const = var_decl->is_const;
}

// Declares a function with an empty type, which `sema_resolve_function` fills in; a method gets its mangled name.
static void sema_declare_function(SemaContext *ctx, AstDecl *decl) {
  AstDeclFunction *func_decl = &decl->decl_function;

  const char *name = decl->name.text;
  bool owner_ok = true;

  if (func_decl->owner) {
    Symbol *owner_sym = scope_lookup(ctx, func_decl->owner->type_named.name);
    Type *owner_type = owner_sym && owner_sym->kind == SYMBOL_TYPE ? owner_sym->type : sema_type(ctx, func_decl->owner);

    if (type_can_have_methods(owner_type)) {
      name = mangle_name(ctx, owner_type, decl->name.text);
    } else {
      if (owner_type && owner_type != type_error) {
        sema_error(ctx,
                   func_decl->owner->loc,
                   "Cannot declare method '%s' on type '%s'",
                   decl->name.text,
                   type_display_name(owner_type));
      }
      owner_ok = false;
    }
  }

  Type *func_type = arena_alloc(&ctx->comp_unit->arena, sizeof(Type));
  *func_type = (Type){
    .kind = TYPE_KIND_FUNCTION,
    .name = name,
  };

  if (owner_ok) {
    sema_declare(ctx, decl, name, SYMBOL_FUNCTION, func_type);
  } else {
    decl->symbol = symbol_new(ctx, name, SYMBOL_FUNCTION, func_type, decl->name.loc);
    decl->symbol->decl = decl;
  }
}

static void sema_declare_decl(SemaContext *ctx, AstDecl *decl) {
  switch (decl->kind) {
  case AST_DECL_STRUCT:
    sema_declare_struct(ctx, decl);
    break;

  case AST_DECL_ENUM:
    sema_declare_enum(ctx, decl);
    break;

  case AST_DECL_GLOBAL_VAR:
    sema_declare_global_var(ctx, decl);
    break;

  case AST_DECL_FUNCTION:
    sema_declare_function(ctx, decl);
    break;

  case AST_DECL_INVALID:
    sema_error(ctx, decl->loc, "Invalid declaration");
    break;
  }
}

// Resolve: types

// Reports field `index` of a struct if an earlier one has the same name.
static bool sema_is_duplicate_field(SemaContext *ctx, const AstDecl *decl, uint32_t index) {
  const AstDeclStruct *struct_decl = &decl->decl_struct;
  const AstStructField *field = &struct_decl->fields[index];

  for (uint32_t i = 0; i < index; i++) {
    if (struct_decl->fields[i].name.text != field->name.text) continue;

    sema_error(ctx, field->name.loc, "Duplicate field '%s' in struct '%s'", field->name.text, decl->name.text);
    sema_note(ctx, struct_decl->fields[i].name.loc, "Previously declared here");
    return true;
  }

  return false;
}

// Rounds `offset` up to a multiple of `align`, a power of two.
static inline size_t align_to(size_t offset, size_t align) {
  return (offset + align - 1) & ~(align - 1);
}

// Lays out the fields of a struct. An invalid struct still gets a size, so its uses report nothing more.
static void sema_resolve_struct(SemaContext *ctx, AstDecl *decl) {
  AstDeclStruct *struct_decl = &decl->decl_struct;
  Symbol *sym = decl->symbol;

  uint32_t field_count = struct_decl->field_count;
  TypeField *fields = arena_alloc(&ctx->comp_unit->arena, sizeof(TypeField) * field_count);

  uint64_t current_offset = 0;
  uint32_t max_align = 1;

  if (field_count == 0) {
    sema_error(ctx, decl->name.loc, "Struct '%s' has no fields", decl->name.text);
  }

  for (uint32_t i = 0; i < field_count; i++) {
    AstStructField *field = &struct_decl->fields[i];

    Type *field_type =
      sema_require_storage(ctx, field->name.loc, "field", field->name.text, sema_type(ctx, field->type));

    if (sema_is_duplicate_field(ctx, decl, i)) {
      field_type = type_error;
    }

    current_offset = align_to(current_offset, type_alignment(field_type));

    fields[i] = (TypeField){.name = field->name.text, .type = field_type, .offset = current_offset};

    current_offset += type_size(field_type);
    max_align = type_alignment(field_type) > max_align ? type_alignment(field_type) : max_align;
  }

  uint64_t total_size = align_to(current_offset, max_align);

  if (total_size > TYPE_MAX_SIZE) {
    sema_error(ctx, decl->name.loc, "Struct '%s' is too large", decl->name.text);
    total_size = 1;
  }

  // Only an invalid struct has no size, which would count as not resolved
  if (total_size == 0) total_size = 1;

  sym->type->size = total_size;
  sym->type->alignment = max_align;
  sym->type->structure.fields = fields;
  sym->type->structure.field_count = field_count;
}

// Reports variant `index` of an enum if an earlier one has the same name.
static bool sema_is_duplicate_variant(SemaContext *ctx, const AstDecl *decl, uint32_t index) {
  const AstDeclEnum *enum_decl = &decl->decl_enum;
  const AstEnumVariant *variant = &enum_decl->variants[index];

  for (uint32_t i = 0; i < index; i++) {
    if (enum_decl->variants[i].name.text != variant->name.text) continue;

    sema_error(ctx, variant->name.loc, "Duplicate variant '%s' of enum '%s'", variant->name.text, decl->name.text);
    sema_note(ctx, enum_decl->variants[i].name.loc, "Previously declared here");
    return true;
  }

  return false;
}

// Types an explicit variant value, or makes one from `next_value`; NULL after an error.
static AstExpr *sema_enum_variant_value(SemaContext *ctx, AstEnumVariant *variant, Type *base_type,
                                        int64_t next_value) {
  if (!variant->value) {
    AstExprLiteral literal;
    sema_make_int_literal(next_value, &literal);

    if (!type_int_fits(base_type, literal.int_value.negative, literal.int_value.magnitude)) {
      sema_error(ctx,
                 variant->name.loc,
                 "Enum variant '%s' has value %ld, which does not fit in type '%s'",
                 variant->name.text,
                 next_value,
                 type_display_name(base_type));
    }

    variant->value = ast_expr_new(&ctx->comp_unit->arena, AST_EXPR_LITERAL, variant->name.loc);
    sema_set_constant(ctx, variant->value, literal);
    return variant->value;
  }

  Type *value_type = sema_expr(ctx, variant->value);
  if (value_type == type_error) return NULL;

  if (!type_can_widen_to(value_type, base_type)) {
    sema_error(ctx,
               variant->name.loc,
               "Enum variant '%s' has type '%s', which cannot be converted to '%s'",
               variant->name.text,
               type_display_name(value_type),
               type_display_name(base_type));
    return NULL;
  }

  sema_coerce(ctx, &variant->value, base_type);

  if (!variant->value->constant) {
    sema_error(ctx, variant->name.loc, "Enum variant '%s' must be a constant", variant->name.text);
    return NULL;
  }

  return variant->value;
}

static void sema_resolve_enum(SemaContext *ctx, AstDecl *decl) {
  AstDeclEnum *enum_decl = &decl->decl_enum;
  TypeEnum *enumeration = &decl->symbol->type->enumeration;
  uint32_t variant_count = enum_decl->variant_count;

  if (variant_count == 0) {
    sema_error(ctx, decl->name.loc, "Enum '%s' has no variants", decl->name.text);
    return;
  }

  TypeEnumVariant *variants = arena_alloc(&ctx->comp_unit->arena, sizeof(TypeEnumVariant) * variant_count);
  int64_t next_value = 0;

  for (uint32_t i = 0; i < variant_count; i++) {
    AstEnumVariant *variant = &enum_decl->variants[i];
    variants[i] = (TypeEnumVariant){.name = variant->name.text};

    AstExpr *value = sema_enum_variant_value(ctx, variant, enumeration->base_type, next_value);
    if (!value || sema_is_duplicate_variant(ctx, decl, i)) continue;

    int64_t number;
    if (sema_int_literal(value, &number)) next_value = number + 1;

    variants[i].value = value;
  }

  enumeration->variants = variants;
  enumeration->variant_count = variant_count;
}

// Reports the first part of an initializer that is not a constant or an implicit cast of one.
static bool sema_check_constant(SemaContext *ctx, const AstExpr *expr, const Symbol *var_sym) {
  if (expr->constant) return true;

  switch (expr->kind) {
  case AST_EXPR_ARRAY_LITERAL: {
    const AstExprArrayLiteral *array_literal = &expr->expr_array_literal;
    if (array_literal->is_repeat) return sema_check_constant(ctx, array_literal->repeat.value, var_sym);

    for (uint32_t i = 0; i < array_literal->list.element_count; i++) {
      if (!sema_check_constant(ctx, array_literal->list.elements[i].value, var_sym)) return false;
    }
    return true;
  }

  case AST_EXPR_STRUCT_LITERAL:
    for (uint32_t i = 0; i < expr->expr_struct_literal.field_count; i++) {
      if (!sema_check_constant(ctx, expr->expr_struct_literal.fields[i].value, var_sym)) return false;
    }
    return true;

  case AST_EXPR_CAST:
    if (expr->expr_cast.implicit && expr->expr_cast.operand->constant) return true;
    break;

  default:
    break;
  }

  sema_error(ctx,
             expr->loc,
             "Initializer of global %s '%s' must be a constant",
             variable_noun(var_sym->is_const),
             var_sym->name);
  return false;
}

// Types the initializer of a global, which also gives the type when there is no annotation.
static void sema_type_global_init(SemaContext *ctx, AstDecl *decl) {
  AstDeclGlobalVar *var_decl = &decl->decl_global_var;
  Symbol *var_sym = decl->symbol;
  AstExpr *init = var_decl->init;

  bool is_inferred_array = sema_is_inferred_array(var_decl->type);
  if (!init && !is_inferred_array) return;

  Type *type = var_sym->type;
  if (is_inferred_array) {
    type = sema_inferred_array_type(ctx, var_decl->type, init);
  } else if (var_decl->type) {
    if (type == type_error) return;
    sema_expr_hint(ctx, init, type);
  } else {
    type = sema_expr(ctx, init);

    if (var_sym->is_const && init->constant && type_is_untyped(type)) {
      var_sym->type = type;
      sema_set_constant_value(var_sym, init);
      return;
    }

    type = type_default(type);
  }

  if (type == type_error || !init) return;

  Type *init_type = init->type;
  if (init_type == type_error) return;

  if (!type_can_widen_to(init_type, type)) {
    sema_error(ctx,
               init->loc,
               "Cannot initialize global %s '%s' of type '%s' with a value of type '%s'",
               variable_noun(var_sym->is_const),
               var_sym->name,
               type_display_name(type),
               type_display_name(init_type));
    return;
  }

  sema_coerce(ctx, &var_decl->init, type);
  if (!sema_check_constant(ctx, var_decl->init, var_sym)) return;

  if (var_sym->type == type_error) {
    var_sym->type = sema_require_storage(ctx, decl->name.loc, variable_noun(var_decl->is_const), var_sym->name, type);
  }

  sema_set_constant_value(var_sym, var_decl->init);
}

// Resolves the annotation of a global and drops an `undef` or invalid initializer.
static void sema_resolve_global_var(SemaContext *ctx, AstDecl *decl) {
  AstDeclGlobalVar *var_decl = &decl->decl_global_var;
  Symbol *var_sym = decl->symbol;
  AstExpr *init = var_decl->init;

  if (var_decl->type && !sema_is_inferred_array(var_decl->type)) {
    Type *type = sema_type(ctx, var_decl->type);
    var_sym->type = sema_require_storage(ctx, decl->name.loc, variable_noun(var_decl->is_const), var_sym->name, type);
  }

  if (var_decl->is_extern && (init || !var_decl->type)) {
    sema_error(ctx,
               decl->name.loc,
               "Extern %s '%s' needs a type and cannot have an initializer",
               variable_noun(var_decl->is_const),
               var_sym->name);
    var_decl->init = NULL;
  } else if (init && init->kind == AST_EXPR_LITERAL && init->expr_literal.kind == AST_LITERAL_UNDEF) {
    if (!var_decl->type) {
      const char *what = var_decl->is_const ? "Constant" : "Variable";
      sema_error(ctx, decl->name.loc, "%s '%s' needs a type", what, var_sym->name);
    } else if (var_decl->is_const) {
      sema_error(ctx, decl->name.loc, "Constant '%s' must be initialized", var_sym->name);
    }
    var_decl->init = NULL;
  }

  sema_type_global_init(ctx, decl);
}

static void sema_resolve_function(SemaContext *ctx, AstDecl *decl) {
  AstDeclFunction *func_decl = &decl->decl_function;
  Symbol *sym = decl->symbol;

  Type *return_type = sema_type(ctx, func_decl->return_type);

  Type **param_types = arena_alloc(&ctx->comp_unit->arena, sizeof(Type *) * func_decl->param_count);
  uint32_t required_count = 0;

  for (uint32_t i = 0; i < func_decl->param_count; i++) {
    AstParam *param = &func_decl->params[i];
    param_types[i] =
      sema_require_storage(ctx, param->name.loc, "parameter", param->name.text, sema_type(ctx, param->type));

    if (param->default_value) continue;

    // The required count lags behind `i` once any earlier parameter has a default
    if (required_count != i) {
      sema_error(ctx,
                 param->name.loc,
                 "Required parameter '%s' cannot follow a parameter with a default value",
                 param->name.text);
    }
    required_count++;
  }

  if (func_decl->is_variadic && required_count != func_decl->param_count) {
    uint32_t first_default = 0;
    while (!func_decl->params[first_default].default_value) {
      first_default++;
    }

    sema_error(ctx,
               func_decl->params[first_default].name.loc,
               "Variadic function '%s' cannot have default values",
               decl->name.text);
  }

  sym->type->function = (TypeFunction){
    .return_type = return_type,
    .param_types = param_types,
    .param_count = func_decl->param_count,
    .required_count = required_count,
    .is_variadic = func_decl->is_variadic,
  };
}

// Resolves a declaration once; false after reporting one that depends on itself.
static bool sema_resolve_decl(SemaContext *ctx, AstDecl *decl) {
  Symbol *sym = decl->symbol;

  if (sym->resolve_state == SYMBOL_STATE_RESOLVED) return true;

  if (sym->resolve_state == SYMBOL_STATE_RESOLVING) {
    sema_error(ctx, sym->loc, "'%s' depends on itself", sym->name);
    return false;
  }

  sym->resolve_state = SYMBOL_STATE_RESOLVING;

  switch (decl->kind) {
  case AST_DECL_STRUCT:
    sema_resolve_struct(ctx, decl);
    break;

  case AST_DECL_ENUM:
    sema_resolve_enum(ctx, decl);
    break;

  case AST_DECL_GLOBAL_VAR:
    sema_resolve_global_var(ctx, decl);
    break;

  case AST_DECL_FUNCTION:
    sema_resolve_function(ctx, decl);
    break;

  case AST_DECL_INVALID:
    UNREACHABLE("sema_resolve_decl: invalid declaration");
  }

  sym->resolve_state = SYMBOL_STATE_RESOLVED;
  return true;
}

// Defaults: field and parameter values, which can depend on any resolved declaration

// Types a default value, a literal that converts to `type`; `what` and `name` are for errors.
static void sema_default_value(SemaContext *ctx, AstExpr **slot, Type *type, const char *what, const char *name) {
  AstExpr *value = *slot;

  Type *value_type = sema_expr_hint(ctx, value, type);
  if (value_type == type_error) {
    return;
  }

  bool empty_struct = value->kind == AST_EXPR_STRUCT_LITERAL && value->expr_struct_literal.field_count == 0;

  if (!value->constant && !empty_struct) {
    sema_error(ctx, value->loc, "Default value for %s '%s' must be a literal", what, name);
    return;
  }

  if (!type_can_widen_to(value_type, type)) {
    sema_error(ctx,
               value->loc,
               "Default value for %s '%s' has type '%s', which cannot be converted to '%s'",
               what,
               name,
               type_display_name(value_type),
               type_display_name(type));
    return;
  }

  sema_coerce(ctx, slot, type);
}

static void sema_defaults_struct(SemaContext *ctx, AstDecl *decl) {
  AstDeclStruct *struct_decl = &decl->decl_struct;
  TypeField *fields = decl->symbol->type->structure.fields;

  for (uint32_t i = 0; i < struct_decl->field_count; i++) {
    AstStructField *field = &struct_decl->fields[i];
    if (!field->default_value) continue;

    sema_default_value(ctx, &field->default_value, fields[i].type, "field", field->name.text);
    fields[i].default_value = field->default_value;
  }
}

static void sema_defaults_function(SemaContext *ctx, AstDecl *decl) {
  AstDeclFunction *func_decl = &decl->decl_function;
  Type **param_types = decl->symbol->type->function.param_types;

  for (uint32_t i = 0; i < func_decl->param_count; i++) {
    AstParam *param = &func_decl->params[i];
    if (!param->default_value) continue;

    sema_default_value(ctx, &param->default_value, param_types[i], "parameter", param->name.text);
  }
}

static void sema_defaults_decl(SemaContext *ctx, AstDecl *decl) {
  switch (decl->kind) {
  case AST_DECL_STRUCT:
    sema_defaults_struct(ctx, decl);
    break;

  case AST_DECL_FUNCTION:
    sema_defaults_function(ctx, decl);
    break;

  // Enums have no defaults, and globals are typed during resolve, where others need the value of a constant
  case AST_DECL_ENUM:
  case AST_DECL_GLOBAL_VAR:
  case AST_DECL_INVALID:
    break;
  }
}

// Check: function bodies

// Whether `stmt` always returns; a loop never counts, and a block is judged by its last statement.
static bool stmt_is_terminating(const AstStmt *stmt) {
  switch (stmt->kind) {
  case AST_STMT_RETURN:
    return true;

  case AST_STMT_BLOCK: {
    const AstStmtBlock *block_stmt = &stmt->stmt_block;
    if (block_stmt->stmt_count == 0) return false;

    const AstStmt *last_stmt = block_stmt->stmts[block_stmt->stmt_count - 1];
    return stmt_is_terminating(last_stmt);
  }

  case AST_STMT_IF: {
    const AstStmtIf *if_stmt = &stmt->stmt_if;
    if (!if_stmt->else_branch) return false;

    return stmt_is_terminating(if_stmt->then_branch) && stmt_is_terminating(if_stmt->else_branch);
  }

  case AST_STMT_MATCH: {
    const AstStmtMatch *match_stmt = &stmt->stmt_match;
    if (!match_stmt->default_body && !match_stmt->is_exhaustive) return false;

    for (uint32_t i = 0; i < match_stmt->case_count; i++) {
      if (!stmt_is_terminating(match_stmt->cases[i].body)) return false;
    }

    return !match_stmt->default_body || stmt_is_terminating(match_stmt->default_body);
  }

  case AST_STMT_EXPRESSION:
  case AST_STMT_LOCAL_VAR:
  case AST_STMT_BREAK:
  case AST_STMT_CONTINUE:
  case AST_STMT_DEFER:
  case AST_STMT_WHILE:
  case AST_STMT_FOR:
  case AST_STMT_INVALID:
    return false;
  }

  UNREACHABLE("stmt_is_terminating: unhandled statement kind");
}

static void sema_check_function(SemaContext *ctx, AstDecl *decl) {
  AstDeclFunction *func_decl = &decl->decl_function;
  assert(decl->symbol && "declare creates the symbol of every function");

  if (func_decl->is_extern) {
    return;
  }

  ctx->current_function = decl;
  uint32_t outer_start = scope_enter(ctx);

  Type *func_type = decl->symbol->type;

  for (uint32_t i = 0; i < func_decl->param_count; i++) {
    AstParam *param = &func_decl->params[i];
    Type *param_type = func_type->function.param_types[i];

    param->symbol = sema_declare_local(ctx, param->name.text, param_type, param->name.loc);
  }

  // The body shares the scope of the parameters, so a local cannot repeat the name of a parameter
  sema_block_stmts(ctx, func_decl->body);

  if (!stmt_is_terminating(func_decl->body)) {
    Type *return_type = func_type->function.return_type;
    if (!type_is_void(return_type)) {
      sema_error(ctx,
                 func_decl->body->loc,
                 "Function '%s' with non-void return type '%s' does not return a value on all paths",
                 decl->name.text,
                 type_display_name(return_type));
    }
  }

  scope_exit(ctx, outer_start);
  ctx->current_function = NULL;
}

// Complete: the fields that struct literals leave out

static bool struct_literal_sets_field(const AstExprStructLiteral *struct_literal, uint32_t offset) {
  for (uint32_t i = 0; i < struct_literal->field_count; i++) {
    if (struct_literal->fields[i].offset == offset) {
      return true;
    }
  }
  return false;
}

// Adds the omitted fields that have a default ahead of the written ones, so the defaults are evaluated first.
static void sema_complete_struct_literal(SemaContext *ctx, AstExpr *expr) {
  AstExprStructLiteral *struct_literal = &expr->expr_struct_literal;
  const TypeStruct *structure = &expr->type->structure;

  AstExprStructLiteralField *fields =
    arena_alloc(&ctx->comp_unit->arena, sizeof(AstExprStructLiteralField) * structure->field_count);
  uint32_t field_count = 0;

  for (uint32_t i = 0; i < structure->field_count; i++) {
    const TypeField *field = &structure->fields[i];
    if (!field->default_value || struct_literal_sets_field(struct_literal, field->offset)) continue;

    fields[field_count++] = (AstExprStructLiteralField){
      .name = {.text = field->name, .loc = expr->loc},
      .value = field->default_value,
      .offset = field->offset,
    };
  }

  for (uint32_t i = 0; i < struct_literal->field_count; i++) {
    fields[field_count++] = struct_literal->fields[i];
  }

  struct_literal->fields = fields;
  struct_literal->field_count = field_count;
}

// Type semantic analysis functions

static Type *sema_type_impl(SemaContext *ctx, AstType *ast_type);

static Type *sema_type_named(SemaContext *ctx, AstType *ast_type) {
  AstTypeNamed *named_ast_type = &ast_type->type_named;
  assert(named_ast_type->name && "the parser always provides the name of a named type");

  Symbol *sym = scope_lookup(ctx, named_ast_type->name);
  if (!sym) {
    sema_error(ctx, ast_type->loc, "Undefined type '%s'", named_ast_type->name);
    return type_error;
  }

  if (sym->kind == SYMBOL_LOCAL_VAR && sym->type == type_error) return type_error;

  if (sym->kind != SYMBOL_TYPE) {
    sema_error(ctx, ast_type->loc, "'%s' is %s, not a type", named_ast_type->name, describe_symbol(sym));
    sema_note(ctx, sym->loc, "Declared here");
    return type_error;
  }

  return sym->type;
}

static Type *sema_type_pointer(SemaContext *ctx, AstType *ast_type) {
  bool is_raw = ast_type->kind == AST_TYPE_RAW_POINTER;
  AstType *base_ast_type = is_raw ? ast_type->type_raw_pointer.base_type : ast_type->type_pointer.base_type;

  Type *base_type = sema_type_impl(ctx, base_ast_type);

  if (base_type == type_error) {
    return type_error;
  }

  return is_raw ? type_raw_pointer_to(ctx->comp_unit, base_type) : type_pointer_to(ctx->comp_unit, base_type);
}

static Type *sema_type_array(SemaContext *ctx, AstType *ast_type) {
  AstTypeArray *array_ast_type = &ast_type->type_array;

  if (!array_ast_type->length_expr) {
    sema_error(ctx, ast_type->loc, "Array with inferred length '[_]' must have an initializer");
    return type_error;
  }

  Type *elem_type = sema_type_impl(ctx, array_ast_type->elem_type);
  Type *length_type = sema_expr(ctx, array_ast_type->length_expr);

  if (elem_type == type_error || length_type == type_error) {
    return type_error;
  }

  if (!type_is_integer(length_type)) {
    sema_error(ctx,
               array_ast_type->length_expr->loc,
               "Array length must be an integer, got '%s'",
               type_display_name(length_type));
    return type_error;
  }

  if (!array_ast_type->length_expr->constant) {
    sema_error(ctx, array_ast_type->length_expr->loc, "Array length must be an integer literal");
    return type_error;
  }

  bool negative;
  uint64_t length;
  if (!sema_int_literal_parts(array_ast_type->length_expr, &negative, &length)) {
    UNREACHABLE("sema_type_array: an integer literal has an integer value");
  }

  if (negative || length == 0) {
    sema_error(ctx, array_ast_type->length_expr->loc, "Array length must be greater than zero");
    return type_error;
  }

  // A bad element type is about the whole type, a bad size about the length
  SourceLoc loc = type_has_storage(elem_type) ? array_ast_type->length_expr->loc : ast_type->loc;
  return sema_array_of(ctx, loc, elem_type, length);
}

static Type *sema_type_slice(SemaContext *ctx, AstType *ast_type) {
  Type *elem_type = sema_type_impl(ctx, ast_type->type_slice.elem_type);

  if (elem_type == type_error) {
    return type_error;
  }

  if (type_is_void(elem_type)) {
    sema_error(ctx, ast_type->loc, "Cannot make a slice of 'void'");
    return type_error;
  }

  return type_slice_of(ctx->comp_unit, elem_type);
}

// Resolves a type but not the layout of the structs it names, which a pointer or a slice does not need.
static Type *sema_type_impl(SemaContext *ctx, AstType *ast_type) {
  if (!ast_type) {
    return type_void;
  }

  switch (ast_type->kind) {
  case AST_TYPE_INVALID:
    sema_error(ctx, ast_type->loc, "Invalid type");
    return type_error;
  case AST_TYPE_NAMED:
    return sema_type_named(ctx, ast_type);
  case AST_TYPE_POINTER:
  case AST_TYPE_RAW_POINTER:
    return sema_type_pointer(ctx, ast_type);
  case AST_TYPE_ARRAY:
    return sema_type_array(ctx, ast_type);
  case AST_TYPE_SLICE:
    return sema_type_slice(ctx, ast_type);
  }

  sema_error(ctx, ast_type->loc, "Unknown type kind");
  return type_error;
}

// Resolves the struct that a value of `type` contains; false if it contains itself.
static bool sema_complete_type(SemaContext *ctx, Type *type) {
  while (type_is_array(type)) {
    type = type->array.elem_type;
  }

  return !type_is_struct(type) || sema_resolve_decl(ctx, type->structure.decl);
}

// Resolves the type of a value, including its layout; no type means void.
Type *sema_type(SemaContext *ctx, AstType *ast_type) {
  Type *type = sema_type_impl(ctx, ast_type);
  return sema_complete_type(ctx, type) ? type : type_error;
}

// Semantic analysis functions

// The builtin types have no source line.
static void sema_init_builtins(SemaContext *ctx) {
#define TYPE_DEFINE(kind, size, ident)                                   \
  if (!type_is_internal(type_##ident)) {                                 \
    const char *name = st_intern(&ctx->comp_unit->intern_table, #ident); \
    scope_insert(ctx, name, SYMBOL_TYPE, type_##ident, NO_LOC);          \
  }
  TYPES_BUILTIN(TYPE_DEFINE)
#undef TYPE_DEFINE
}

void sema_init(SemaContext *ctx, CompilationUnit *comp_unit) {
  ctx->comp_unit = comp_unit;
  ctx->locals = NULL;
  ctx->scope_start = 0;
  ctx->scope_depth = 0;
  ctx->next_symbol_id = 1;
  ctx->loop_depth = 0;
  ctx->in_defer = false;
  ctx->current_function = NULL;
  ctx->struct_literals = NULL;
  ctx->pending_arrays = NULL;

  st_init(&ctx->symbol_table, 1024);
  sema_init_builtins(ctx);
}

void sema_free(SemaContext *ctx) {
  da_free(ctx->locals);
  da_free(ctx->struct_literals);
  da_free(ctx->pending_arrays);
  st_free(&ctx->symbol_table);
}

static bool sema_is_type_decl(const AstDecl *decl) {
  return decl->kind == AST_DECL_STRUCT || decl->kind == AST_DECL_ENUM;
}

void sema_program(SemaContext *ctx, AstProgram *program) {
  // Declare every name, structs and enums first so that the owner type of a method exists
  for (uint32_t i = 0; i < program->decl_count; i++) {
    if (sema_is_type_decl(program->decls[i])) {
      sema_declare_decl(ctx, program->decls[i]);
    }
  }

  for (uint32_t i = 0; i < program->decl_count; i++) {
    if (!sema_is_type_decl(program->decls[i])) {
      sema_declare_decl(ctx, program->decls[i]);
    }
  }

  // Resolve signatures and struct layouts, which can name any declaration
  for (uint32_t i = 0; i < program->decl_count; i++) {
    sema_resolve_decl(ctx, program->decls[i]);
  }

  for (size_t i = 0; i < da_len(ctx->pending_arrays); i++) {
    const PendingArray *pending = &ctx->pending_arrays[i];
    Type *elem_type = pending->type->array.elem_type;
    sema_check_array_size(ctx, pending->loc, elem_type, type_size(elem_type), pending->type->array.length);
  }

  // Type the defaults only now, as one can depend on the declaration it belongs to
  for (uint32_t i = 0; i < program->decl_count; i++) {
    sema_defaults_decl(ctx, program->decls[i]);
  }

  // Check function bodies, whose calls copy the typed defaults
  for (uint32_t i = 0; i < program->decl_count; i++) {
    if (program->decls[i]->kind == AST_DECL_FUNCTION) {
      sema_check_function(ctx, program->decls[i]);
    }
  }

  // Only a valid literal is sure to fit, and nothing reads an invalid one
  if (ctx->comp_unit->diags.error_count > 0) return;

  for (size_t i = 0; i < da_len(ctx->struct_literals); i++) {
    sema_complete_struct_literal(ctx, ctx->struct_literals[i]);
  }
}

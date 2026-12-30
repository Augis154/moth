#include "debug.h"

#include "lib/array.h"
#include "types.h"

#include <stdio.h>

static const char *token_strings[TOKEN_COUNT];
static const char *unop_strings[];
static const char *binop_strings[];
static const char *logicop_strings[];
static const char *ir_op_strings[];

// Token printing functions

static const char *render_token_kind(TokenKind kind) {
  if (kind < 0 || kind >= TOKEN_COUNT) {
    return "Unknown";
  }
  return token_strings[kind];
}

void debug_print_token(Token token) {
  switch (token.kind) {
  case TOKEN_ERROR:
    printf("Error: %.*s\n", (int)token.lexeme_len, token.lexeme);
    break;
  case TOKEN_INT:
  case TOKEN_FLOAT:
  case TOKEN_IDENT:
    printf("Token: %s %.*s\n", render_token_kind(token.kind), (int)token.lexeme_len, token.lexeme);
    break;
  default:
    printf("Token: %s\n", render_token_kind(token.kind));
  }
}

// AST printing functions

static void print_ast_type(const AstType *ast_type) {
  switch (ast_type->kind) {
  case AST_TYPE_NAMED:
    printf("%s", ast_type->type_named.name);
    return;
  case AST_TYPE_POINTER:
    printf("*");
    return print_ast_type(ast_type->type_pointer.base_type);
  case AST_TYPE_RAW_POINTER:
    printf("[*]");
    return print_ast_type(ast_type->type_raw_pointer.base_type);

  case AST_TYPE_ARRAY:
    // An inferred length has no expression, which prints as `_`
    printf("[");
    debug_print_ast_expr(ast_type->type_array.length_expr);
    printf("]");
    return print_ast_type(ast_type->type_array.elem_type);
  case AST_TYPE_SLICE:
    printf("[]");
    return print_ast_type(ast_type->type_slice.elem_type);

  case AST_TYPE_INVALID:
    printf("<invalid type node>");
    return;
  }

  printf("<unknown type node>");
}

// Anything but printable ASCII is printed as `\xNN`.
static void print_string(const char *data, uint32_t length) {
  printf("\"");
  for (uint32_t i = 0; i < length; i++) {
    uint8_t byte = (uint8_t)data[i];
    bool is_plain = byte >= 32 && byte < 127 && byte != '"' && byte != '\\';
    printf(is_plain ? "%c" : "\\x%02X", byte);
  }
  printf("\"");
}

static void print_literal(const AstExprLiteral *literal) {
  switch (literal->kind) {
  case AST_LITERAL_INT:
    printf("%s%lu", literal->int_value.negative ? "-" : "", (unsigned long)literal->int_value.magnitude);
    return;
  case AST_LITERAL_FLOAT:
    printf("%f", literal->float_value);
    return;
  case AST_LITERAL_CHAR:
    if (literal->code_point >= 32 && literal->code_point < 127) {
      printf("'%c'", (char)literal->code_point);
    } else {
      printf("'U+%04X'", literal->code_point);
    }
    return;
  case AST_LITERAL_STRING:
    return print_string(literal->string_value.data, literal->string_value.length);
  case AST_LITERAL_TRUE:
    printf("true");
    return;
  case AST_LITERAL_FALSE:
    printf("false");
    return;
  case AST_LITERAL_NULL:
    printf("null");
    return;
  case AST_LITERAL_UNDEF:
    printf("undef");
    return;
  }

  printf("<unknown literal type>");
}

// Prints `(name a b ...)`.
static void print_expr_list(const char *name, AstExpr **exprs, size_t count) {
  printf("(%s", name);
  for (size_t i = 0; i < count; i++) {
    printf(" ");
    debug_print_ast_expr(exprs[i]);
  }
  printf(")");
}

// The arguments after the name are the expressions to list
#define print_exprs(name, ...)                                                                              \
  print_expr_list(name, (AstExpr *[]){__VA_ARGS__}, sizeof((AstExpr *[]){__VA_ARGS__}) / sizeof(AstExpr *))

static void print_array_literal(const AstExprArrayLiteral *array_literal) {
  if (array_literal->is_repeat) {
    print_exprs("array-repeat", array_literal->repeat.value, array_literal->repeat.length_expr);
    return;
  }

  printf("(array-literal");
  for (uint32_t i = 0; i < array_literal->list.element_count; i++) {
    const AstArrayElement *element = &array_literal->list.elements[i];

    printf(" ");
    if (element->index_expr) {
      print_exprs("sparse", element->index_expr, element->value);
    } else {
      debug_print_ast_expr(element->value);
    }
  }
  printf(")");
}

static void print_struct_literal(const AstExprStructLiteral *struct_literal) {
  // The parser only builds a named type for a struct literal
  printf("(struct-literal %s", struct_literal->type ? struct_literal->type->type_named.name : ".");
  for (uint32_t i = 0; i < struct_literal->field_count; i++) {
    const AstExprStructLiteralField *field = &struct_literal->fields[i];

    printf(" ");
    if (field->name.text) {
      print_exprs(field->name.text, field->value);
    } else {
      debug_print_ast_expr(field->value);
    }
  }
  printf(")");
}

void debug_print_ast_expr(AstExpr *expr) {
  // A slice bound or an array length that was left out
  if (!expr) {
    printf("_");
    return;
  }

  switch (expr->kind) {
  case AST_EXPR_LITERAL:
    return print_literal(&expr->expr_literal);
  case AST_EXPR_IDENTIFIER:
    printf("%s", expr->expr_identifier.name);
    return;

  case AST_EXPR_ARRAY_LITERAL:
    return print_array_literal(&expr->expr_array_literal);
  case AST_EXPR_STRUCT_LITERAL:
    return print_struct_literal(&expr->expr_struct_literal);

  case AST_EXPR_ADDR_OF:
    return print_exprs("&", expr->expr_addr_of.operand);
  case AST_EXPR_DEREF:
    return print_exprs(".*", expr->expr_deref.operand);
  case AST_EXPR_SUBSCRIPT:
    return print_exprs("[]", expr->expr_subscript.target, expr->expr_subscript.index);
  case AST_EXPR_SLICE:
    return print_exprs("[:]", expr->expr_slice.target, expr->expr_slice.start, expr->expr_slice.end);

  case AST_EXPR_MEMBER:
    printf("(. ");
    debug_print_ast_expr(expr->expr_member.object);
    printf(" %s)", expr->expr_member.member.text);
    return;

  case AST_EXPR_CALL:
    printf("(call ");
    debug_print_ast_expr(expr->expr_call.callee);
    for (uint32_t i = 0; i < expr->expr_call.arg_count; i++) {
      printf(" ");
      debug_print_ast_expr(expr->expr_call.args[i]);
    }
    printf(")");
    return;

  case AST_EXPR_UNARY:
    return print_exprs(unop_strings[expr->expr_unary.op], expr->expr_unary.operand);
  case AST_EXPR_BINARY:
    return print_exprs(binop_strings[expr->expr_binary.op], expr->expr_binary.left, expr->expr_binary.right);
  case AST_EXPR_LOGICAL:
    return print_exprs(logicop_strings[expr->expr_logical.op], expr->expr_logical.left, expr->expr_logical.right);

  case AST_EXPR_CAST:
    // Sema adds the implicit casts, which have no written type
    printf(expr->expr_cast.implicit ? "(implicit-cast " : "(cast ");
    debug_print_ast_expr(expr->expr_cast.operand);
    printf(" ");
    if (expr->expr_cast.target_type) {
      print_ast_type(expr->expr_cast.target_type);
    } else {
      printf("%s", type_display_name(expr->type));
    }
    printf(")");
    return;

  case AST_EXPR_SIZEOF:
    printf("(sizeof ");
    print_ast_type(expr->expr_sizeof.type);
    printf(")");
    return;

  case AST_EXPR_ASSIGN: {
    char name[8];
    const char *op = expr->expr_assign.is_compound ? binop_strings[expr->expr_assign.compound_op] : "";
    snprintf(name, sizeof(name), "%s=", op);
    return print_exprs(name, expr->expr_assign.target, expr->expr_assign.value);
  }

  case AST_EXPR_INVALID:
    printf("<invalid expr node>");
    return;
  }

  printf("<unknown expr node type>");
}

static void print_indent(int depth) {
  printf("%*s", depth * 2, "");
}

// Prints `label: expr` on a line of its own.
static void print_labeled_expr(int depth, const char *label, AstExpr *expr) {
  print_indent(depth);
  printf("%s: ", label);
  debug_print_ast_expr(expr);
  printf("\n");
}

static void print_stmt(AstStmt *stmt, int depth);

// Prints `label:` and the statement below it, one level deeper.
static void print_labeled_stmt(int depth, const char *label, AstStmt *stmt) {
  print_indent(depth);
  printf("%s:\n", label);
  print_stmt(stmt, depth + 1);
}

// Prints `label: name: type = value` and ends the line; the type and the value can be NULL.
static void print_typed_name(const char *label, const char *name, const AstType *ast_type, AstExpr *value) {
  printf("%s: %s", label, name);
  if (ast_type) {
    printf(": ");
    print_ast_type(ast_type);
  }
  if (value) {
    printf(" = ");
    debug_print_ast_expr(value);
  }
  printf("\n");
}

static void print_stmt(AstStmt *stmt, int depth) {
  print_indent(depth);

  if (!stmt) {
    printf("<null stmt>\n");
    return;
  }

  switch (stmt->kind) {
  case AST_STMT_BLOCK:
    printf("Block Statement:\n");
    for (uint32_t i = 0; i < stmt->stmt_block.stmt_count; i++) {
      print_stmt(stmt->stmt_block.stmts[i], depth + 1);
    }
    return;

  case AST_STMT_EXPRESSION:
    printf("Expression Statement: ");
    debug_print_ast_expr(stmt->stmt_expression.expression);
    printf("\n");
    return;

  case AST_STMT_LOCAL_VAR: {
    const AstStmtLocalVar *local_var_stmt = &stmt->stmt_local_var;
    const char *label = local_var_stmt->is_const ? "Constant Declaration" : "Variable Declaration";
    return print_typed_name(label, local_var_stmt->name.text, local_var_stmt->type, local_var_stmt->init);
  }

  case AST_STMT_RETURN:
    printf("Return Statement\n");
    if (stmt->stmt_return.value) print_labeled_expr(depth + 1, "Value", stmt->stmt_return.value);
    return;
  case AST_STMT_BREAK:
    printf("Break Statement\n");
    return;
  case AST_STMT_CONTINUE:
    printf("Continue Statement\n");
    return;
  case AST_STMT_DEFER:
    printf("Defer Statement\n");
    print_labeled_stmt(depth + 1, "Body", stmt->stmt_defer.body);
    return;

  case AST_STMT_IF:
    printf("If Statement:\n");
    print_labeled_expr(depth + 1, "Condition", stmt->stmt_if.condition);
    print_labeled_stmt(depth + 1, "Then Branch", stmt->stmt_if.then_branch);
    if (stmt->stmt_if.else_branch) print_labeled_stmt(depth + 1, "Else Branch", stmt->stmt_if.else_branch);
    return;

  case AST_STMT_WHILE:
    printf("While Statement:\n");
    print_labeled_expr(depth + 1, "Condition", stmt->stmt_while.condition);
    print_labeled_stmt(depth + 1, "Body", stmt->stmt_while.body);
    return;

  case AST_STMT_FOR: {
    printf("For Statement: %s%s", stmt->stmt_for.by_ref ? "&" : "", stmt->stmt_for.var.text);
    if (stmt->stmt_for.index.text) printf(", %s", stmt->stmt_for.index.text);
    printf("\n");

    if (stmt->stmt_for.iterable) {
      print_labeled_expr(depth + 1, "Iterable", stmt->stmt_for.iterable);
    } else {
      print_labeled_expr(depth + 1, "Start", stmt->stmt_for.start);
      print_labeled_expr(depth + 1, "End", stmt->stmt_for.end);
    }

    print_labeled_stmt(depth + 1, "Body", stmt->stmt_for.body);
    return;
  }

  case AST_STMT_MATCH:
    printf("Match Statement:\n");
    print_labeled_expr(depth + 1, "Value", stmt->stmt_match.value);
    for (uint32_t i = 0; i < stmt->stmt_match.case_count; i++) {
      const AstStmtMatchCase *match_case = &stmt->stmt_match.cases[i];

      for (uint32_t j = 0; j < match_case->pattern_count; j++) {
        print_labeled_expr(depth + 1, "Case", match_case->patterns[j]);
      }

      print_stmt(match_case->body, depth + 2);
    }
    if (stmt->stmt_match.default_body) {
      print_labeled_stmt(depth + 1, "Default", stmt->stmt_match.default_body);
    }
    return;

  case AST_STMT_INVALID:
    printf("<invalid statement node>\n");
    return;
  }

  printf("<unknown statement type>\n");
}

void debug_print_ast_stmt(AstStmt *stmt) {
  print_stmt(stmt, 0);
}

void debug_print_ast_decl(AstDecl *decl) {
  if (!decl) {
    printf("<null decl>\n");
    return;
  }

  switch (decl->kind) {
  case AST_DECL_STRUCT:
    printf("Struct Declaration: %s\n", decl->name.text);
    for (uint32_t i = 0; i < decl->decl_struct.field_count; i++) {
      AstStructField *field = &decl->decl_struct.fields[i];
      print_indent(1);
      print_typed_name("Field", field->name.text, field->type, field->default_value);
    }
    return;

  case AST_DECL_ENUM:
    printf("Enum Declaration: %s\n", decl->name.text);
    for (uint32_t i = 0; i < decl->decl_enum.variant_count; i++) {
      AstEnumVariant *variant = &decl->decl_enum.variants[i];
      print_indent(1);
      print_typed_name("Variant", variant->name.text, decl->decl_enum.type, variant->value);
    }
    return;

  case AST_DECL_GLOBAL_VAR: {
    const AstDeclGlobalVar *var_decl = &decl->decl_global_var;
    const char *label = var_decl->is_const ? "Global Constant Declaration" : "Global Variable Declaration";
    if (var_decl->is_extern) printf("Extern ");
    return print_typed_name(label, decl->name.text, var_decl->type, var_decl->init);
  }

  case AST_DECL_FUNCTION:
    printf("%s%sFunction Declaration: ",
           decl->decl_function.is_extern ? "Extern " : "",
           decl->decl_function.is_variadic ? "Variadic " : "");
    if (decl->decl_function.owner) {
      print_ast_type(decl->decl_function.owner);
      printf(".");
    }
    printf("%s", decl->name.text);
    if (decl->decl_function.return_type) {
      printf(" -> ");
      print_ast_type(decl->decl_function.return_type);
    }
    printf("\n");

    for (uint32_t i = 0; i < decl->decl_function.param_count; i++) {
      AstParam *param = &decl->decl_function.params[i];
      print_indent(1);
      print_typed_name("Param", param->name.text, param->type, param->default_value);
    }
    if (!decl->decl_function.is_extern) print_labeled_stmt(1, "Body", decl->decl_function.body);
    return;

  case AST_DECL_INVALID:
    printf("<invalid declaration node>\n");
    return;
  }

  printf("<unknown declaration type>\n");
}

void debug_print_ast_program(AstProgram *program) {
  for (size_t i = 0; i < program->decl_count; i++) {
    debug_print_ast_decl(program->decls[i]);
  }
}

// IR printing functions

// The name of an IR type such as `i32`, `ptr` or `agg0`; the result is valid until a few more calls are made.
static const char *ir_type_name(IrType type) {
  static char buffers[4][16];
  static unsigned next_buffer;
  char *buf = buffers[next_buffer++ % 4];

  switch (type.kind) {
  case IR_TYPE_NONE:
    return "void";
  case IR_TYPE_INT:
    snprintf(buf, 16, "%c%u", type.is_signed ? 'i' : 'u', type.size * 8);
    break;
  case IR_TYPE_FLOAT:
    snprintf(buf, 16, "f%u", type.size * 8);
    break;
  case IR_TYPE_PTR:
    return "ptr";
  case IR_TYPE_AGG:
    snprintf(buf, 16, "agg%u", type.agg.id);
    break;
  }

  return buf;
}

static const char *reg_type_name(const IrFunction *func, IrReg reg) {
  return reg.id < da_len(func->reg_types) ? ir_type_name(func->reg_types[reg.id]) : "?";
}

static void print_ir_call(const IrFunction *func, const IrCall *call) {
  printf("CALL %s(", call->callee);
  for (uint32_t i = 0; i < call->arg_count; i++) {
    if (i > 0) printf(", ");
    if (call->is_variadic && i == call->fixed_count) printf("..., ");

    printf("r%u:%s", call->args[i].id, reg_type_name(func, call->args[i]));
  }
  if (call->is_variadic && call->arg_count == call->fixed_count) printf(", ...");
  printf(")");
}

// Prints an instruction without its result.
static void print_ir_op(const IrFunction *func, const IrInstr *instr) {
  switch (instr->op) {
  case IR_OP_NONE:
    printf("<none>");
    return;

  // Define a register from a constant or another register
  case IR_OP_LOAD_INT:
    printf("%ld", instr->int_lit);
    return;
  case IR_OP_LOAD_FLOAT:
    printf("%g", instr->float_lit);
    return;
  case IR_OP_GLOBAL_ADDR:
    printf("GLOBAL_ADDR data[%u]", instr->data.id);
    return;
  case IR_OP_COPY:
    printf("r%u", instr->arg1.id);
    return;

  // Memory
  case IR_OP_ALLOC:
    printf("ALLOC %u align %u", instr->alloc.size, instr->alloc.alignment);
    return;
  case IR_OP_LOAD:
    printf("LOAD [r%u]", instr->arg1.id);
    return;
  case IR_OP_STORE:
    printf("STORE [r%u] = r%u:%s", instr->arg2.id, instr->arg1.id, reg_type_name(func, instr->arg1));
    return;
  case IR_OP_MEMCPY:
    printf("MEMCPY src=[r%u], dst=[r%u], size=%ld", instr->arg1.id, instr->arg2.id, instr->int_lit);
    return;

  // Unary arithmetic and logic
  case IR_OP_NEGATE:
  case IR_OP_NOT:
  case IR_OP_BIT_NOT:
    printf("%sr%u", ir_op_strings[instr->op], instr->arg1.id);
    return;

  // Binary arithmetic, comparisons and bitwise operations
  case IR_OP_ADD:
  case IR_OP_SUB:
  case IR_OP_MUL:
  case IR_OP_DIV:
  case IR_OP_MOD:
  case IR_OP_CMP_EQ:
  case IR_OP_CMP_NE:
  case IR_OP_CMP_LT:
  case IR_OP_CMP_GT:
  case IR_OP_CMP_LE:
  case IR_OP_CMP_GE:
  case IR_OP_BIT_OR:
  case IR_OP_BIT_XOR:
  case IR_OP_BIT_AND:
  case IR_OP_SHL:
  case IR_OP_SHR:
    printf("r%u %s r%u", instr->arg1.id, ir_op_strings[instr->op], instr->arg2.id);
    return;

  // Conversions
  case IR_OP_ITOF:
  case IR_OP_FTOI:
  case IR_OP_SEXT:
  case IR_OP_ZEXT:
  case IR_OP_TRUNC:
  case IR_OP_FEXT:
  case IR_OP_FTRUNC:
    printf("%s r%u", ir_op_strings[instr->op], instr->arg1.id);
    return;

  // Control flow within a function
  case IR_OP_LABEL:
    printf("@l%u:", instr->target.id);
    return;
  case IR_OP_JUMP:
    printf("JUMP @l%u", instr->target.id);
    return;
  case IR_OP_JNZ:
    printf("JNZ r%u, @l%u, @l%u", instr->arg1.id, instr->target_true.id, instr->target_false.id);
    return;

  // Calls and returns
  case IR_OP_CALL:
    return print_ir_call(func, &instr->call);
  case IR_OP_RETURN:
    printf("RETURN");
    if (instr->arg1.id != IR_NULL_REG.id) printf(" r%u", instr->arg1.id);
    return;

  case IR_OP_TRAP:
    printf("TRAP");
    return;
  }

  printf("<unknown instruction>");
}

void debug_print_ir_function(IrFunction *func) {
  for (size_t i = 0; i < da_len(func->instrs); i++) {
    const IrInstr *instr = &func->instrs[i];

    printf("%4zu  ", i);

    // A call to a void function has a result register too, but no value
    if (!ir_type_is_void(func->reg_types[instr->result.id])) {
      printf("r%u:%s = ", instr->result.id, reg_type_name(func, instr->result));
    }

    print_ir_op(func, instr);
    printf("\n");
  }
}

// Prints the bytes of a global in hex, with `data[N]` in place of the address of another item.
static void print_ir_bytes(const IrData *data) {
  size_t reloc_index = 0;

  printf("{");
  for (uint32_t i = 0; i < data->size;) {
    if (reloc_index < da_len(data->relocs) && data->relocs[reloc_index].offset == i) {
      printf(" data[%u]", data->relocs[reloc_index++].target.id);
      i += 8;
    } else {
      printf(" %02X", data->bytes[i++]);
    }
  }
  printf(" }");
}

// GLOBAL_ADDR names a data item by this index.
static void print_ir_data(const IrData *data, size_t index) {
  printf("Data[%zu]: %s", index, data->name);

  if (data->is_extern) {
    printf(" extern\n");
    return;
  }

  printf(" = size %u align %u ", data->size, data->alignment);

  if (data->bytes == NULL) {
    printf("zeroed");
  } else if (data->is_const) {
    print_string((const char *)data->bytes, data->size); // Only string literals are const
  } else {
    print_ir_bytes(data);
  }
  printf("\n");
}

void debug_print_ir_module(IrModule *module) {
  for (size_t i = 0; i < da_len(module->aggregates); i++) {
    IrAggregate *agg = &module->aggregates[i];

    printf("Aggregate: %s = align %u {", agg->name, agg->alignment);
    for (size_t j = 0; j < da_len(agg->fields); j++) {
      printf("%s %s x%u", j > 0 ? "," : "", ir_type_name(agg->fields[j].type), agg->fields[j].count);
    }
    printf(" }\n");
  }

  for (size_t i = 0; i < da_len(module->data); i++) {
    print_ir_data(&module->data[i], i);
  }

  for (size_t i = 0; i < da_len(module->functions); i++) {
    IrFunction *func = &module->functions[i];

    printf("Function: %s(", func->name);
    for (uint32_t j = 0; j < func->param_count; j++) {
      printf("%sr%u:%s", j > 0 ? ", " : "", func->params[j].id, reg_type_name(func, func->params[j]));
    }
    printf(") -> %s\n", ir_type_name(func->return_type));

    debug_print_ir_function(func);
  }
}

// String tables

static const char *token_strings[TOKEN_COUNT] = {
#define TOKEN_NAME(token, name) [token] = name,
  TOKEN_LIST(TOKEN_NAME)
#undef TOKEN_NAME
};

static const char *unop_strings[] = {
  [UNOP_NEGATE] = "-",
  [UNOP_NOT] = "!",
  [UNOP_BIT_NOT] = "~",
};

static const char *binop_strings[] = {
  [BINOP_ADD] = "+",
  [BINOP_SUB] = "-",
  [BINOP_MUL] = "*",
  [BINOP_DIV] = "/",
  [BINOP_MOD] = "%",

  [BINOP_EQ] = "==",
  [BINOP_NOT_EQ] = "!=",
  [BINOP_LESS] = "<",
  [BINOP_GREATER] = ">",
  [BINOP_LESS_EQ] = "<=",
  [BINOP_GREATER_EQ] = ">=",

  [BINOP_BIT_AND] = "&",
  [BINOP_BIT_XOR] = "^",
  [BINOP_BIT_OR] = "|",
  [BINOP_SHL] = "<<",
  [BINOP_SHR] = ">>",
};

static const char *logicop_strings[] = {
  [LOGIC_OR] = "||",
  [LOGIC_AND] = "&&",
};

static const char *ir_op_strings[] = {
  [IR_OP_NEGATE] = "-",
  [IR_OP_NOT] = "!",
  [IR_OP_BIT_NOT] = "~",

  [IR_OP_ADD] = "+",
  [IR_OP_SUB] = "-",
  [IR_OP_MUL] = "*",
  [IR_OP_DIV] = "/",
  [IR_OP_MOD] = "%",

  [IR_OP_CMP_EQ] = "==",
  [IR_OP_CMP_NE] = "!=",
  [IR_OP_CMP_LT] = "<",
  [IR_OP_CMP_GT] = ">",
  [IR_OP_CMP_LE] = "<=",
  [IR_OP_CMP_GE] = ">=",

  [IR_OP_BIT_OR] = "|",
  [IR_OP_BIT_XOR] = "^",
  [IR_OP_BIT_AND] = "&",
  [IR_OP_SHL] = "<<",
  [IR_OP_SHR] = ">>",

  [IR_OP_ITOF] = "ITOF",
  [IR_OP_FTOI] = "FTOI",
  [IR_OP_SEXT] = "SEXT",
  [IR_OP_ZEXT] = "ZEXT",
  [IR_OP_TRUNC] = "TRUNC",
  [IR_OP_FEXT] = "FEXT",
  [IR_OP_FTRUNC] = "FTRUNC",
};

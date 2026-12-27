#ifndef DEBUG_H
#define DEBUG_H

#include "ast.h"
#include "ir.h"
#include "token.h"

void debug_print_token(Token token);

void debug_print_ast_expr(AstExpr *expr);
void debug_print_ast_stmt(AstStmt *stmt);
void debug_print_ast_decl(AstDecl *decl);
void debug_print_ast_program(AstProgram *program);

void debug_print_ir_function(IrFunction *func);
void debug_print_ir_module(IrModule *module);

#endif // DEBUG_H

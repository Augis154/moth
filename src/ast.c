#include "ast.h"

// Node constructors

AstExpr *ast_expr_new(Arena *arena, AstExprKind kind, SourceLoc loc) {
  AstExpr *expr = arena_calloc(arena, sizeof(AstExpr));

  expr->kind = kind;
  expr->loc = loc;

  return expr;
}

AstStmt *ast_stmt_new(Arena *arena, AstStmtKind kind, SourceLoc loc) {
  AstStmt *stmt = arena_calloc(arena, sizeof(AstStmt));

  stmt->kind = kind;
  stmt->loc = loc;

  return stmt;
}

AstDecl *ast_decl_new(Arena *arena, AstDeclKind kind, SourceLoc loc) {
  AstDecl *decl = arena_calloc(arena, sizeof(AstDecl));

  decl->kind = kind;
  decl->loc = loc;

  return decl;
}

AstType *ast_type_new(Arena *arena, AstTypeKind kind, SourceLoc loc) {
  AstType *ast_type = arena_calloc(arena, sizeof(AstType));

  ast_type->kind = kind;
  ast_type->loc = loc;

  return ast_type;
}

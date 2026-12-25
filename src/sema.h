#ifndef SEMA_H
#define SEMA_H

#include "ast.h"
#include "common.h"
#include "compiler.h"
#include "lib/arena.h"
#include "lib/str_table.h"

#include <stdint.h>

typedef enum {
  SYMBOL_LOCAL_VAR,
  SYMBOL_GLOBAL_VAR,
  SYMBOL_FUNCTION,
  SYMBOL_TYPE,
} SymbolKind;

typedef enum {
  SYMBOL_STATE_UNRESOLVED,
  SYMBOL_STATE_RESOLVING,
  SYMBOL_STATE_RESOLVED,
} SymbolState;

typedef struct {
  bool is_placeholder;
} SymbolLocal;

// A named entity, and the source of truth for what a name means. The AST points at its symbol and the symbol at its
// type; only a struct type points back, so that its layout can be resolved when it is needed.
struct Symbol_ {
  SymbolKind kind;
  uint32_t id;
  SourceLoc loc;

  const char *name;
  Type *type;
  bool is_const;
  AstExprLiteral *constant; // The value that replaces the uses of a scalar constant, or NULL

  SymbolState resolve_state;

  union {
    SymbolLocal local; // SYMBOL_LOCAL_VAR
    AstDecl *decl;     // SYMBOL_FUNCTION and SYMBOL_TYPE: the declaration, NULL for a builtin type
  };
};

// An array type that was written before the size of its elements was known.
typedef struct {
  Type *type;
  SourceLoc loc;
} PendingArray;

typedef struct {
  CompilationUnit *comp_unit;

  StrTable symbol_table; // The global scope

  Symbol **locals;      // Every local that is visible now, innermost last; globals are in the symbol table
  uint32_t scope_start; // Index in `locals` where the current scope begins
  uint32_t scope_depth; // 0 is the global scope

  AstDeclFunction *current_function;

  uint32_t next_symbol_id;
  uint32_t loop_depth;

  AstExpr **struct_literals;    // Completed once every default value is typed
  PendingArray *pending_arrays; // Checked for their size once every struct is laid out
} SemaContext;

void sema_init(SemaContext *ctx, CompilationUnit *comp_unit);
void sema_free(SemaContext *ctx);

Type *sema_expr(SemaContext *ctx, AstExpr *expr);
Type *sema_expr_hint(SemaContext *ctx, AstExpr *expr, Type *hint);
void sema_stmt(SemaContext *ctx, AstStmt *stmt);
Type *sema_type(SemaContext *ctx, AstType *ast_type);

void sema_program(SemaContext *ctx, AstProgram *program);

#endif // SEMA_H
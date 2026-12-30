#ifndef AST_H
#define AST_H

#include "common.h"
#include "lib/arena.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
  UNOP_NEGATE,
  UNOP_NOT,
  UNOP_BIT_NOT,
} UnaryOp;

typedef enum {
  BINOP_ADD,
  BINOP_SUB,
  BINOP_MUL,
  BINOP_DIV,
  BINOP_MOD,

  BINOP_LESS,
  BINOP_GREATER,
  BINOP_EQ,
  BINOP_NOT_EQ,
  BINOP_LESS_EQ,
  BINOP_GREATER_EQ,

  BINOP_BIT_OR,
  BINOP_BIT_XOR,
  BINOP_BIT_AND,
  BINOP_SHL,
  BINOP_SHR,
} BinaryOp;

typedef enum {
  LOGIC_OR,
  LOGIC_AND,
} LogicalOp;

// A name in the source and where it is written, which is where diagnostics about it point
typedef struct {
  const char *text; // Interned; NULL when the name is absent
  SourceLoc loc;
} AstName;

// Expression nodes

typedef enum {
  AST_EXPR_INVALID,

  // Leaves
  AST_EXPR_LITERAL,
  AST_EXPR_IDENTIFIER,

  // Composite literals
  AST_EXPR_ARRAY_LITERAL,
  AST_EXPR_STRUCT_LITERAL,

  // Access: address-of, dereference, subscript and call
  AST_EXPR_ADDR_OF,
  AST_EXPR_DEREF,
  AST_EXPR_SUBSCRIPT,
  AST_EXPR_SLICE,
  AST_EXPR_MEMBER,
  AST_EXPR_CALL,

  // Operators
  AST_EXPR_UNARY,
  AST_EXPR_BINARY,
  AST_EXPR_LOGICAL,
  AST_EXPR_CAST,
  AST_EXPR_SIZEOF,

  // Mutation
  AST_EXPR_ASSIGN,
} AstExprKind;

typedef enum {
  AST_LITERAL_INT,
  AST_LITERAL_FLOAT,

  AST_LITERAL_CHAR,
  AST_LITERAL_STRING,

  AST_LITERAL_TRUE,
  AST_LITERAL_FALSE,

  AST_LITERAL_NULL,
  AST_LITERAL_UNDEF,
} AstLiteralKind;

typedef struct {
  AstLiteralKind kind;
  union {
    struct {
      uint64_t magnitude;
      bool negative;
    } int_value;
    double float_value;
    uint32_t code_point;
    struct {
      const char *data;
      uint32_t length;
    } string_value;
  };
} AstExprLiteral;

typedef struct {
  const char *name;
  Symbol *symbol; // Filled in by sema
} AstExprIdentifier;

typedef struct {
  AstExpr *index_expr; // NULL if sequential
  AstExpr *value;
  uint32_t index; // Filled in by sema
  SourceLoc loc;
} AstArrayElement;

typedef struct {
  bool is_repeat;
  union {
    // Regular list: [1, 2, 3]
    // Sparse list: [2: 1, 5: 2]
    struct {
      AstArrayElement *elements;
      uint32_t element_count;
      bool is_sparse;
    } list;

    // Repeat syntax: [0; 256]
    struct {
      AstExpr *value;
      AstExpr *length_expr;
    } repeat;
  };
} AstExprArrayLiteral;

typedef struct {
  AstName name; // Its text is NULL when the initialiser is unnamed, and its location is then the value's
  AstExpr *value;
  uint32_t offset; // Filled in by sema
} AstExprStructLiteralField;

typedef struct {
  AstType *type;                     // NULL when the struct type comes from context
  AstExprStructLiteralField *fields; // Sema adds the omitted fields that have a default, ahead of the written ones
  uint32_t field_count;
} AstExprStructLiteral;

typedef struct {
  AstExpr *operand;
} AstExprAddrOf;

typedef struct {
  AstExpr *operand;
} AstExprDeref;

typedef struct {
  AstExpr *target;
  AstExpr *index;
} AstExprSubscript;

typedef struct {
  AstExpr *target;
  AstExpr *start;
  AstExpr *end;
} AstExprSlice;

typedef struct {
  AstExpr *object;
  AstName member;
  uint32_t offset; // Filled in by sema
} AstExprMember;

typedef struct {
  AstExpr *callee;
  AstExpr **args; // Sema adds the receiver of a method call and the defaults of omitted parameters
  uint32_t arg_count;
  Symbol *symbol; // Filled in by sema
} AstExprCall;

typedef struct {
  UnaryOp op;
  AstExpr *operand;
} AstExprUnary;

typedef struct {
  BinaryOp op;
  AstExpr *left;
  AstExpr *right;
} AstExprBinary;

typedef struct {
  LogicalOp op;
  AstExpr *left;
  AstExpr *right;
} AstExprLogical;

typedef struct {
  AstExpr *operand;
  AstType *target_type;
  bool implicit;
} AstExprCast;

typedef struct {
  AstType *type;
} AstExprSizeof;

typedef struct {
  AstExpr *target;
  AstExpr *value;

  bool is_compound;
  BinaryOp compound_op;
} AstExprAssign;

struct AstExpr_ {
  AstExprKind kind;
  SourceLoc loc;
  Type *type;               // Filled in by sema
  AstExprLiteral *constant; // Filled in by sema: the value if it is known at compile time, otherwise NULL

  union {
    AstExprLiteral expr_literal;
    AstExprIdentifier expr_identifier;

    AstExprArrayLiteral expr_array_literal;
    AstExprStructLiteral expr_struct_literal;

    AstExprAddrOf expr_addr_of;
    AstExprDeref expr_deref;
    AstExprSubscript expr_subscript;
    AstExprSlice expr_slice;
    AstExprMember expr_member;
    AstExprCall expr_call;

    AstExprUnary expr_unary;
    AstExprBinary expr_binary;
    AstExprLogical expr_logical;
    AstExprCast expr_cast;
    AstExprSizeof expr_sizeof;

    AstExprAssign expr_assign;
  };
};

// Statement nodes

typedef enum {
  AST_STMT_INVALID,

  AST_STMT_BLOCK,
  AST_STMT_EXPRESSION,
  AST_STMT_LOCAL_VAR,

  AST_STMT_RETURN,
  AST_STMT_BREAK,
  AST_STMT_CONTINUE,
  AST_STMT_DEFER,

  AST_STMT_IF,
  AST_STMT_WHILE,
  AST_STMT_FOR,
  AST_STMT_MATCH,
} AstStmtKind;

typedef struct {
  AstStmt **stmts;
  uint32_t stmt_count;
} AstStmtBlock;

typedef struct {
  AstExpr *expression;
} AstStmtExpression;

typedef struct {
  AstName name;
  AstType *type;
  AstExpr *init;
  bool is_const;

  Symbol *symbol; // Filled in by sema
  bool is_undef;  // Filled in by sema
} AstStmtLocalVar;

typedef struct {
  AstExpr *value;
} AstStmtReturn;

typedef struct {
  AstStmt *body;
} AstStmtDefer;

typedef struct {
  AstExpr *condition;
  AstStmt *then_branch;
  AstStmt *else_branch;
} AstStmtIf;

typedef struct {
  AstExpr *condition;
  AstStmt *body;
} AstStmtWhile;

typedef struct {
  AstName var;   // The loop variable: a counter or an element
  AstName index; // Its text is NULL without an index
  bool by_ref;   // The variable is a pointer to the element

  // Either a range, with `end` excluded, or an iterable; the unused fields are NULL
  AstExpr *start;
  AstExpr *end;
  AstExpr *iterable;

  AstStmt *body;

  Symbol *var_symbol;   // Filled in by sema
  Symbol *index_symbol; // Filled in by sema
} AstStmtFor;

typedef struct {
  AstExpr **patterns;
  uint32_t pattern_count;
  AstStmt *body;
} AstStmtMatchCase;

typedef struct {
  AstExpr *value;
  AstStmtMatchCase *cases;
  uint32_t case_count;
  AstStmt *default_body;

  bool is_exhaustive; // Filled in by sema
} AstStmtMatch;

struct AstStmt_ {
  AstStmtKind kind;
  SourceLoc loc;

  union {
    AstStmtBlock stmt_block;
    AstStmtExpression stmt_expression;
    AstStmtLocalVar stmt_local_var;

    AstStmtReturn stmt_return;
    AstStmtDefer stmt_defer;

    AstStmtIf stmt_if;
    AstStmtWhile stmt_while;
    AstStmtFor stmt_for;
    AstStmtMatch stmt_match;
  };
};

// Declaration nodes

typedef enum {
  AST_DECL_INVALID,
  AST_DECL_STRUCT,
  AST_DECL_ENUM,
  AST_DECL_GLOBAL_VAR,
  AST_DECL_FUNCTION,
} AstDeclKind;

typedef struct {
  AstName name;
  AstType *type;
  AstExpr *default_value;
} AstStructField;

typedef struct {
  AstStructField *fields;
  uint32_t field_count;
} AstDeclStruct;

typedef struct {
  AstName name;
  AstExpr *value;
} AstEnumVariant;

typedef struct {
  AstType *type;

  AstEnumVariant *variants;
  uint32_t variant_count;
} AstDeclEnum;

typedef struct {
  AstType *type;
  AstExpr *init;

  bool is_extern;
  bool is_const;
} AstDeclGlobalVar;

typedef struct {
  AstName name;
  AstType *type;
  AstExpr *default_value;
  Symbol *symbol; // Filled in by sema
} AstParam;

typedef struct {
  AstType *return_type;
  AstStmt *body;

  AstParam *params;
  uint32_t param_count;

  bool is_extern;
  bool is_variadic;

  AstType *owner; // NULL if not a method
} AstDeclFunction;

struct AstDecl_ {
  AstDeclKind kind;
  SourceLoc loc;
  AstName name; // Of a method, without its owner

  Symbol *symbol; // Filled in by sema

  union {
    AstDeclStruct decl_struct;
    AstDeclEnum decl_enum;
    AstDeclGlobalVar decl_global_var;
    AstDeclFunction decl_function;
  };
};

// Type nodes

typedef enum {
  AST_TYPE_INVALID,

  AST_TYPE_NAMED,
  AST_TYPE_POINTER,
  AST_TYPE_RAW_POINTER,
  AST_TYPE_ARRAY,
  AST_TYPE_SLICE,
} AstTypeKind;

typedef struct {
  const char *name;
} AstTypeNamed;

typedef struct {
  AstType *base_type;
} AstTypePointer;

typedef struct {
  AstType *base_type;
} AstTypeRawPointer;

typedef struct {
  AstType *elem_type;
  AstExpr *length_expr;
} AstTypeArray;

typedef struct {
  AstType *elem_type;
} AstTypeSlice;

struct AstType_ {
  AstTypeKind kind;
  SourceLoc loc;

  union {
    AstTypeNamed type_named;
    AstTypePointer type_pointer;
    AstTypeRawPointer type_raw_pointer;
    AstTypeArray type_array;
    AstTypeSlice type_slice;
  };
};

// Program

typedef struct {
  AstDecl **decls;
  uint32_t decl_count;
} AstProgram;

AstExpr *ast_expr_new(Arena *arena, AstExprKind kind, SourceLoc loc);
AstStmt *ast_stmt_new(Arena *arena, AstStmtKind kind, SourceLoc loc);
AstDecl *ast_decl_new(Arena *arena, AstDeclKind kind, SourceLoc loc);
AstType *ast_type_new(Arena *arena, AstTypeKind kind, SourceLoc loc);

#endif // AST_H

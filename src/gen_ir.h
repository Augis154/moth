#ifndef GEN_IR_H
#define GEN_IR_H

#include "ast.h"
#include "ir.h"
#include "lib/arena.h"
#include "lib/str_table.h"
#include "sema.h"

#include <stdbool.h>

typedef struct Loop_ {
  IrLabel continue_label;
  IrLabel break_label;
  uint32_t defer_mark;
  struct Loop_ *parent;
} Loop;

typedef struct {
  Arena arena; // Holds the module and what it points to, apart from interned strings

  IrModule *module;
  uint32_t current_function_index;

  StrTable const_data; // From the bytes of a constant data item to its id plus one

  uint32_t next_label;

  IrReg *symbol_to_slot;    // Locals
  IrDataId *symbol_to_data; // Globals
  IrInstr *entry_allocs;

  AstStmt **deferred_stmts;
  uint32_t deferred_depth; // How many deferred statements are being emitted, one inside another

  Loop *current_loop;
  bool block_terminated;
} IrGenContext;

void gen_ir_init(IrGenContext *ctx, uint32_t symbol_count);
void gen_ir_free(IrGenContext *ctx);

void gen_ir(IrGenContext *ctx, AstProgram *program);

#endif // GEN_IR_H

#ifndef GEN_IR_H
#define GEN_IR_H

#include "ast.h"
#include "compiler.h"
#include "ir.h"
#include "sema.h"

#include <stdbool.h>

typedef struct LoopLabels_ {
  IrLabel continue_label;
  IrLabel break_label;
  struct LoopLabels_ *parent;
} LoopLabels;

typedef struct {
  CompilationUnit *comp_unit;

  IrModule *module;
  uint32_t current_function_index;

  uint32_t next_label;

  IrReg *symbol_to_slot;    // Locals
  IrDataId *symbol_to_data; // Globals
  IrInstr *entry_allocs;

  LoopLabels *current_loop;
  bool block_terminated;
} IrGenContext;

void gen_ir_init(IrGenContext *ctx, CompilationUnit *comp_unit, uint32_t symbol_count);
void gen_ir_free(IrGenContext *ctx);

void gen_ir(IrGenContext *ctx, AstProgram *program);

#endif // GEN_IR_H

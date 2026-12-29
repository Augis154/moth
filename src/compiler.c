#include "compiler.h"

#include "debug.h"
#include "gen_ir.h"
#include "gen_qbe.h"
#include "lib/arena.h"
#include "parser.h"
#include "sema.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

// Compilation unit functions

static void comp_unit_init(CompilationUnit *comp_unit) {
  comp_unit->filename = NULL;
  comp_unit->source = NULL;
  comp_unit->source_len = 0;

  comp_unit->arena = (Arena){0};
  comp_unit->diags = (DiagContext){0};

  st_init(&comp_unit->intern_table, 1024);
  st_init(&comp_unit->type_table, 64);
}

static void comp_unit_free(CompilationUnit *comp_unit) {
  diag_free(&comp_unit->diags);

  if (comp_unit->source) {
    free((void *)comp_unit->source);
    comp_unit->source = NULL;
  }

  st_free(&comp_unit->intern_table);
  st_free(&comp_unit->type_table);

  arena_free(&comp_unit->arena);
}

static void comp_unit_read_source_file(CompilationUnit *comp_unit, const char *filename) {
  comp_unit->filename = filename;

  FILE *file = fopen(filename, "rb");
  if (!file) {
    diag_report(&comp_unit->diags, DIAG_ERROR, NO_LOC, "Could not open file '%s'", filename);
    return;
  }

  long end_pos = -1;
  if (fseek(file, 0, SEEK_END) == 0) {
    end_pos = ftell(file);
  }

  if (end_pos < 0 || fseek(file, 0, SEEK_SET) != 0) {
    diag_report(&comp_unit->diags, DIAG_ERROR, NO_LOC, "Could not determine size of file '%s'", filename);
    fclose(file);
    return;
  }

  size_t file_size = (size_t)end_pos;

  char *buffer = (char *)malloc(file_size + 1);
  assert(buffer != NULL && "Memory allocation failed for source buffer");

  if (fread(buffer, 1, file_size, file) != file_size) {
    diag_report(&comp_unit->diags, DIAG_ERROR, NO_LOC, "Could not read file '%s'", filename);
    free(buffer);
    fclose(file);
    return;
  }

  buffer[file_size] = '\0';

  fclose(file);

  comp_unit->source = buffer;
  comp_unit->source_len = file_size;

  diag_set_source(&comp_unit->diags, filename, buffer, file_size);
}

// Compilation pipeline

static bool compile_unit(CompilationUnit *comp_unit, const CompileOptions *options) {
  comp_unit_read_source_file(comp_unit, options->input_path);
  if (comp_unit->diags.error_count > 0) return false;

  Parser parser;
  parser_init(&parser, comp_unit);

  AstProgram *program = parse_program(&parser);
  if (comp_unit->diags.error_count > 0) return false;

  // Printed before sema changes the tree, so a program with type errors is shown too
  if (options->print_ast) debug_print_ast_program(program);

  SemaContext sema_ctx;
  sema_init(&sema_ctx, comp_unit);

  sema_program(&sema_ctx, program);
  if (comp_unit->diags.error_count > 0) {
    sema_free(&sema_ctx);
    return false;
  }

  IrGenContext ir_ctx;
  gen_ir_init(&ir_ctx, sema_ctx.next_symbol_id);
  gen_ir(&ir_ctx, program);

  // The module does not point into the front end, so the AST, symbols and types can go
  sema_free(&sema_ctx);
  arena_free(&comp_unit->arena);

  if (options->print_ir) debug_print_ir_module(ir_ctx.module);

  bool ok = gen_qbe(options->output_path, ir_ctx.module);

  gen_ir_free(&ir_ctx);

  return ok;
}

bool compile_file(const CompileOptions *options) {
  CompilationUnit comp_unit;
  comp_unit_init(&comp_unit);

  bool ok = compile_unit(&comp_unit, options);
  comp_unit_free(&comp_unit);

  return ok;
}

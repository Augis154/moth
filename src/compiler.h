#ifndef COMPILER_H
#define COMPILER_H

#include "diag.h"
#include "lib/arena.h"
#include "lib/str_table.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
  const char *filename;

  const char *source;
  size_t source_len;

  Arena arena;

  StrTable intern_table;
  StrTable type_table;

  DiagContext diags;
} CompilationUnit;

typedef struct {
  const char *input_path;
  const char *output_path;

  bool print_ast;
  bool print_ir;
} CompileOptions;

bool compile_file(const CompileOptions *options);

#endif // COMPILER_H
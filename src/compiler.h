#ifndef COMPILER_H
#define COMPILER_H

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

  bool had_error;
} CompilationUnit;

bool compile_file(const char *input_path, const char *output_path);

#endif // COMPILER_H
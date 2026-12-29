#ifndef LEXER_H
#define LEXER_H

#include "compiler.h"
#include "token.h"

#include <stddef.h>

typedef struct {
  CompilationUnit *comp_unit;

  const char *source_end;

  const char *token_start;
  const char *current;

  SourceLoc token_loc;
} Lexer;

void lexer_init(Lexer *lex, CompilationUnit *comp_unit);

Token lexer_get_token(Lexer *lex);

#endif // LEXER_H

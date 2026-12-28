#include "lexer.h"

#include "token.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const char *name;
  size_t name_len;
  TokenKind kind;
} Keyword;

static const Keyword keywords[];
static const size_t KEYWORD_COUNT;

// Character helpers

static inline bool reached_end(Lexer *lex) {
  return lex->current >= lex->source_end;
}

static inline char peek(Lexer *lex) {
  if (reached_end(lex)) {
    return '\0';
  }
  return *lex->current;
}

static inline char peek_next(Lexer *lex) {
  if (lex->current + 1 >= lex->source_end) {
    return '\0';
  }
  return *(lex->current + 1);
}

static inline char advance(Lexer *lex) {
  char c = *lex->current++;
  if (c == '\n') {
    lex->line++;
  }
  return c;
}

static bool match(Lexer *lex, char expected) {
  if (peek(lex) != expected) return false;

  advance(lex);
  return true;
}

static inline bool is_alpha(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c == '_');
}

static inline bool is_digit(char c) {
  return c >= '0' && c <= '9';
}

static inline bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static inline bool is_alnum(char c) {
  return is_alpha(c) || is_digit(c);
}

static void skip_whitespace(Lexer *lex) {
  while (1) {
    char c = peek(lex);

    switch (c) {
    case ' ':
    case '\n':
    case '\r':
    case '\t':
      advance(lex);
      continue;

    case '#':
      while (peek(lex) != '\n' && !reached_end(lex)) {
        advance(lex);
      }
      continue;

    default:
      return;
    }
  }
}

// Token builders

static Token new_token(Lexer *lex, TokenKind kind) {
  Token token;
  token.kind = kind;

  token.loc.filename = lex->filename;
  token.loc.line = lex->line;

  token.lexeme = lex->token_start;
  token.lexeme_len = (size_t)(lex->current - lex->token_start);
  return token;
}

static Token error_token(Lexer *lex, const char *message) {
  Token token = new_token(lex, TOKEN_ERROR);
  token.lexeme = arena_strdup(lex->arena, message);
  token.lexeme_len = strlen(message);
  return token;
}

// Number, identifier and quoted literal scanning

static void skip_digits(Lexer *lex) {
  while (is_digit(peek(lex)) || peek(lex) == '_') {
    advance(lex);
  }
}

static Token number(Lexer *lex) {
  // Hex numbers
  if (lex->token_start[0] == '0' && (peek(lex) == 'x' || peek(lex) == 'X')) {
    advance(lex);

    while (is_hex_digit(peek(lex)) || peek(lex) == '_') {
      advance(lex);
    }

    return new_token(lex, TOKEN_INT);
  }

  // Binary numbers
  if (lex->token_start[0] == '0' && (peek(lex) == 'b' || peek(lex) == 'B')) {
    advance(lex);

    while (peek(lex) == '0' || peek(lex) == '1' || peek(lex) == '_') {
      advance(lex);
    }

    return new_token(lex, TOKEN_INT);
  }

  // Decimal and floating-point numbers

  bool is_float = false;

  skip_digits(lex);

  if (peek(lex) == '.' && is_digit(peek_next(lex))) {
    is_float = true;
    advance(lex);
    skip_digits(lex);
  }

  if (peek(lex) == 'f' || peek(lex) == 'F') {
    is_float = true;
    advance(lex);
  }

  return new_token(lex, is_float ? TOKEN_FLOAT : TOKEN_INT);
}

static Token identifier(Lexer *lex) {
  while (is_alnum(peek(lex))) {
    advance(lex);
  }

  char *token_start = (char *)lex->token_start;
  size_t token_len = (size_t)(lex->current - lex->token_start);

  for (size_t i = 0; i < KEYWORD_COUNT; i++) {
    const Keyword keyword = keywords[i];
    if (token_len == keyword.name_len && strncmp(token_start, keyword.name, token_len) == 0) {
      return new_token(lex, keyword.kind);
    }
  }

  return new_token(lex, TOKEN_IDENT);
}

static Token unterminated_token(Lexer *lex, TokenKind kind, uint32_t start_line) {
  const char *message = kind == TOKEN_CHAR ? "Unterminated character literal" : "Unterminated string";
  Token token = error_token(lex, message);
  token.loc.line = start_line;
  return token;
}

// A backslash skips the next character, so an escaped quote does not end the literal.
static Token quoted(Lexer *lex, char end, TokenKind kind) {
  uint32_t start_line = lex->line;

  while (true) {
    char c = peek(lex);

    if (c == '\0') return unterminated_token(lex, kind, start_line);
    if (c == end) break;

    if (c == '\\') advance(lex);
    if (peek(lex) == '\0') return unterminated_token(lex, kind, start_line);

    advance(lex);
  }
  advance(lex);

  return new_token(lex, kind);
}

// Lexer public functions

void lexer_init(Lexer *lex, CompilationUnit *comp_unit) {
  lex->arena = &comp_unit->arena;
  lex->filename = comp_unit->filename;
  lex->source_end = comp_unit->source + comp_unit->source_len;

  lex->token_start = comp_unit->source;
  lex->current = comp_unit->source;
  lex->line = 1;
}

Token lexer_get_token(Lexer *lex) {
  skip_whitespace(lex);

  lex->token_start = lex->current;

  if (reached_end(lex)) {
    return new_token(lex, TOKEN_EOF);
  }

  char c = advance(lex);

  switch (c) {
  // Single-character tokens
  case '(':
    return new_token(lex, TOKEN_LPAREN);
  case ')':
    return new_token(lex, TOKEN_RPAREN);
  case '{':
    return new_token(lex, TOKEN_LBRACE);
  case '}':
    return new_token(lex, TOKEN_RBRACE);
  case '[':
    return new_token(lex, TOKEN_LBRACKET);
  case ']':
    return new_token(lex, TOKEN_RBRACKET);

  case ',':
    return new_token(lex, TOKEN_COMMA);
  case ':':
    return new_token(lex, TOKEN_COLON);
  case ';':
    return new_token(lex, TOKEN_SEMICOLON);
  case '~':
    return new_token(lex, TOKEN_TILDE);

  // Tokens of one or more characters
  case '+':
    if (match(lex, '=')) return new_token(lex, TOKEN_PLUS_EQ);
    return new_token(lex, TOKEN_PLUS);
  case '-':
    if (match(lex, '=')) return new_token(lex, TOKEN_MINUS_EQ);
    return new_token(lex, TOKEN_MINUS);
  case '*':
    if (match(lex, '=')) return new_token(lex, TOKEN_STAR_EQ);
    return new_token(lex, TOKEN_STAR);
  case '/':
    if (match(lex, '=')) return new_token(lex, TOKEN_SLASH_EQ);
    return new_token(lex, TOKEN_SLASH);
  case '%':
    if (match(lex, '=')) return new_token(lex, TOKEN_PERCENT_EQ);
    return new_token(lex, TOKEN_PERCENT);

  case '|':
    if (match(lex, '|')) return new_token(lex, TOKEN_OR);
    if (match(lex, '=')) return new_token(lex, TOKEN_PIPE_EQ);
    return new_token(lex, TOKEN_PIPE);
  case '^':
    if (match(lex, '=')) return new_token(lex, TOKEN_CARET_EQ);
    return new_token(lex, TOKEN_CARET);
  case '&':
    if (match(lex, '&')) return new_token(lex, TOKEN_AND);
    if (match(lex, '=')) return new_token(lex, TOKEN_AMP_EQ);
    return new_token(lex, TOKEN_AMP);

  case '=':
    if (match(lex, '=')) return new_token(lex, TOKEN_EQ);
    if (match(lex, '>')) return new_token(lex, TOKEN_FAT_ARROW);
    return new_token(lex, TOKEN_ASSIGN);
  case '!':
    if (match(lex, '=')) return new_token(lex, TOKEN_NOT_EQ);
    return new_token(lex, TOKEN_BANG);
  case '<':
    if (match(lex, '<')) return new_token(lex, match(lex, '=') ? TOKEN_SHL_EQ : TOKEN_SHL);
    if (match(lex, '=')) return new_token(lex, TOKEN_LESS_EQ);
    return new_token(lex, TOKEN_LESS);
  case '>':
    if (match(lex, '>')) return new_token(lex, match(lex, '=') ? TOKEN_SHR_EQ : TOKEN_SHR);
    if (match(lex, '=')) return new_token(lex, TOKEN_GREATER_EQ);
    return new_token(lex, TOKEN_GREATER);

  case '.':
    if (match(lex, '*')) return new_token(lex, TOKEN_DEREF);
    if (match(lex, '{')) return new_token(lex, TOKEN_DOT_LBRACE);
    if (match(lex, '.')) return new_token(lex, match(lex, '.') ? TOKEN_ELLIPSIS : TOKEN_DOTDOT);
    return new_token(lex, TOKEN_DOT);

  case '\'':
    return quoted(lex, '\'', TOKEN_CHAR);

  case '"':
    return quoted(lex, '"', TOKEN_STRING);

  default:
    if (is_digit(c)) {
      return number(lex);
    }

    if (is_alpha(c)) {
      return identifier(lex);
    }

    break;
  }

  char error_msg[64];

  if (c >= 0x20 && c < 0x7F) {
    snprintf(error_msg, sizeof(error_msg), "Unexpected character: '%c'", c);
  } else {
    snprintf(error_msg, sizeof(error_msg), "Unexpected byte: 0x%02X", (unsigned)(unsigned char)c);
  }

  return error_token(lex, error_msg);
}

// Keyword table

static const Keyword keywords[] = {
#define KEYWORD_DEF(token, name) {name, sizeof(name) - 1, token},
  TOKENS_KEYWORDS(KEYWORD_DEF)
#undef KEYWORD_DEF
};

static const size_t KEYWORD_COUNT = sizeof(keywords) / sizeof(keywords[0]);

#ifndef TOKEN_H
#define TOKEN_H

#include "common.h"

#include <stddef.h>

#define TOKENS_SPECIAL(X) \
  X(TOKEN_ERROR, "ERROR") \
  X(TOKEN_EOF, "EOF")

// Operators, from loosest to tightest binding
#define TOKENS_OPERATORS(X) \
  X(TOKEN_ASSIGN, "=")      \
                            \
  X(TOKEN_PLUS_EQ, "+=")    \
  X(TOKEN_MINUS_EQ, "-=")   \
  X(TOKEN_STAR_EQ, "*=")    \
  X(TOKEN_SLASH_EQ, "/=")   \
  X(TOKEN_PERCENT_EQ, "%=") \
                            \
  X(TOKEN_PIPE_EQ, "|=")    \
  X(TOKEN_CARET_EQ, "^=")   \
  X(TOKEN_AMP_EQ, "&=")     \
  X(TOKEN_SHL_EQ, "<<=")    \
  X(TOKEN_SHR_EQ, ">>=")    \
                            \
  X(TOKEN_OR, "||")         \
  X(TOKEN_AND, "&&")        \
                            \
  X(TOKEN_EQ, "==")         \
  X(TOKEN_NOT_EQ, "!=")     \
                            \
  X(TOKEN_LESS, "<")        \
  X(TOKEN_GREATER, ">")     \
  X(TOKEN_LESS_EQ, "<=")    \
  X(TOKEN_GREATER_EQ, ">=") \
                            \
  X(TOKEN_PIPE, "|")        \
  X(TOKEN_CARET, "^")       \
  X(TOKEN_AMP, "&")         \
  X(TOKEN_SHL, "<<")        \
  X(TOKEN_SHR, ">>")        \
                            \
  X(TOKEN_PLUS, "+")        \
  X(TOKEN_MINUS, "-")       \
                            \
  X(TOKEN_STAR, "*")        \
  X(TOKEN_SLASH, "/")       \
  X(TOKEN_PERCENT, "%")     \
                            \
  X(TOKEN_BANG, "!")        \
  X(TOKEN_TILDE, "~")       \
  X(TOKEN_DEREF, ".*")

#define TOKENS_SYMBOLS(X)   \
  X(TOKEN_LPAREN, "(")      \
  X(TOKEN_RPAREN, ")")      \
  X(TOKEN_LBRACE, "{")      \
  X(TOKEN_RBRACE, "}")      \
  X(TOKEN_LBRACKET, "[")    \
  X(TOKEN_RBRACKET, "]")    \
                            \
  X(TOKEN_DOT, ".")         \
  X(TOKEN_COMMA, ",")       \
  X(TOKEN_COLON, ":")       \
  X(TOKEN_SEMICOLON, ";")   \
                            \
  X(TOKEN_FAT_ARROW, "=>")  \
  X(TOKEN_DOTDOT, "..")     \
  X(TOKEN_DOT_LBRACE, ".{") \
  X(TOKEN_ELLIPSIS, "...")

#define TOKENS_LITERALS(X)     \
  X(TOKEN_IDENT, "Identifier") \
  X(TOKEN_INT, "Int")          \
  X(TOKEN_FLOAT, "Float")      \
  X(TOKEN_CHAR, "Char")        \
  X(TOKEN_STRING, "String")

#define TOKENS_KEYWORDS(X)      \
  X(TOKEN_VAR, "var")           \
  X(TOKEN_CONST, "const")       \
  X(TOKEN_FN, "fn")             \
  X(TOKEN_STRUCT, "struct")     \
  X(TOKEN_ENUM, "enum")         \
  X(TOKEN_EXTERN, "extern")     \
                                \
  X(TOKEN_IF, "if")             \
  X(TOKEN_ELSE, "else")         \
  X(TOKEN_WHILE, "while")       \
  X(TOKEN_FOR, "for")           \
  X(TOKEN_MATCH, "match")       \
  X(TOKEN_CASE, "case")         \
                                \
  X(TOKEN_RETURN, "return")     \
  X(TOKEN_BREAK, "break")       \
  X(TOKEN_CONTINUE, "continue") \
  X(TOKEN_DEFER, "defer")       \
                                \
  X(TOKEN_TRUE, "true")         \
  X(TOKEN_FALSE, "false")       \
  X(TOKEN_NULL, "null")         \
  X(TOKEN_UNDEF, "undef")       \
                                \
  X(TOKEN_AS, "as")             \
  X(TOKEN_IN, "in")             \
  X(TOKEN_SIZEOF, "sizeof")     \
                                \
  X(TOKEN_UNDERSCORE, "_")

#define TOKEN_LIST(X) \
  TOKENS_SPECIAL(X)   \
  TOKENS_OPERATORS(X) \
  TOKENS_SYMBOLS(X)   \
  TOKENS_LITERALS(X)  \
  TOKENS_KEYWORDS(X)

typedef enum {
#define TOKEN_ENUM(token, name) token,
  TOKEN_LIST(TOKEN_ENUM)
#undef TOKEN_ENUM

  // The number of kinds, used to size tables indexed by TokenKind.
  TOKEN_COUNT,
} TokenKind;

typedef struct {
  TokenKind kind;
  SourceLoc loc;

  const char *lexeme;
  size_t lexeme_len;
} Token;

#endif // TOKEN_H

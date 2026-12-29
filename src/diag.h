#ifndef DIAG_H
#define DIAG_H

#include "common.h"

#include <stdarg.h>
#include <stdint.h>

#define PRINTF_LIKE(fmt, args) __attribute__((format(printf, fmt, args)))

typedef enum {
  DIAG_ERROR,
  DIAG_WARNING,
  DIAG_NOTE,
} DiagSeverity;

typedef struct {
  uint32_t line;   // From 1
  uint32_t column; // From 1, in code points
} SourcePos;

typedef struct {
  const char *filename;
  const char *source;

  uint32_t *line_starts; // Offset of the first byte of each line, ascending

  uint32_t error_count;
  uint32_t warning_count;
} DiagContext;

void diag_set_source(DiagContext *ctx, const char *filename, const char *source, size_t length);

void diag_free(DiagContext *ctx);

// The line and column of `loc`, which must not be NO_LOC.
SourcePos diag_position(const DiagContext *ctx, SourceLoc loc);

void diag_vreport(DiagContext *ctx, DiagSeverity severity, SourceLoc loc, const char *context, const char *fmt,
                  va_list args);

PRINTF_LIKE(4, 5)
void diag_report(DiagContext *ctx, DiagSeverity severity, SourceLoc loc, const char *fmt, ...);

#endif // DIAG_H

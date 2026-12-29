#include "diag.h"

#include "lib/array.h"

#include <stdio.h>
#include <string.h>

void diag_set_source(DiagContext *ctx, const char *filename, const char *source, size_t length) {
  ctx->filename = filename;
  ctx->source = source;

  da_append(ctx->line_starts, 0);
  for (size_t i = 0; i < length; i++) {
    if (source[i] == '\n') da_append(ctx->line_starts, (uint32_t)(i + 1));
  }
}

void diag_free(DiagContext *ctx) {
  da_free(ctx->line_starts);
}

// The number of lines that start at or before `offset`, which is the line it is on.
static uint32_t diag_line_at(const DiagContext *ctx, uint32_t offset) {
  size_t low = 0, high = da_len(ctx->line_starts);

  while (low < high) {
    size_t middle = low + (high - low) / 2;
    if (ctx->line_starts[middle] <= offset) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }

  return (uint32_t)low;
}

SourcePos diag_position(const DiagContext *ctx, SourceLoc loc) {
  uint32_t line = diag_line_at(ctx, loc.offset);
  uint32_t column = 1;

  for (uint32_t i = ctx->line_starts[line - 1]; i < loc.offset; i++) {
    if ((ctx->source[i] & 0xC0) != 0x80) column++;
  }

  return (SourcePos){.line = line, .column = column};
}

static void diag_print_source_line(const DiagContext *ctx, SourceLoc loc, SourcePos pos) {
  uint32_t line_start = ctx->line_starts[pos.line - 1];
  int length = (int)strcspn(ctx->source + line_start, "\n");

  fprintf(stderr, "%5u | %.*s\n", pos.line, length, ctx->source + line_start);

  fprintf(stderr, "      | ");
  for (uint32_t i = line_start; i < loc.offset; i++) {
    if ((ctx->source[i] & 0xC0) == 0x80) continue;
    fputc(ctx->source[i] == '\t' ? '\t' : ' ', stderr);
  }
  fprintf(stderr, "^\n");
}

void diag_vreport(DiagContext *ctx, DiagSeverity severity, SourceLoc loc, const char *context, const char *fmt,
                  va_list args) {

  const char *severity_str = NULL;
  switch (severity) {
  case DIAG_ERROR:
    ctx->error_count++;
    severity_str = "error";
    break;
  case DIAG_WARNING:
    ctx->warning_count++;
    severity_str = "warning";
    break;
  case DIAG_NOTE:
    severity_str = "note";
    break;
  }

  SourcePos pos = {0};

  if (loc.offset != NO_LOC.offset) {
    pos = diag_position(ctx, loc);
    fprintf(stderr, "%s:%u:%u: ", ctx->filename, pos.line, pos.column);
  }

  fprintf(stderr, "%s", severity_str);
  if (context) fprintf(stderr, " %s", context);
  fprintf(stderr, ": ");

  vfprintf(stderr, fmt, args);
  fprintf(stderr, "\n");

  if (loc.offset != NO_LOC.offset) {
    diag_print_source_line(ctx, loc, pos);
  }
}

void diag_report(DiagContext *ctx, DiagSeverity severity, SourceLoc loc, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  diag_vreport(ctx, severity, loc, NULL, fmt, args);
  va_end(args);
}

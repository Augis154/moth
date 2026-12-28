#include "gen_qbe.h"

#include "common.h"
#include "ir.h"
#include "lib/array.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

// Type helpers

static const char *qbe_base_type(IrType type) {
  switch (type.kind) {
  // Integers narrower than 64 bits live in 32-bit registers
  case IR_TYPE_INT:
    return type.size > 4 ? "l" : "w";
  case IR_TYPE_FLOAT:
    return type.size > 4 ? "d" : "s";

  // An aggregate is handled by its address, except in signatures and calls where qbe_abi_type names it
  case IR_TYPE_PTR:
  case IR_TYPE_AGG:
    return "l";
  case IR_TYPE_NONE:
    break;
  }

  UNREACHABLE("qbe_base_type: value without a type");
}

// Only the low bytes of a narrow integer are stored.
static const char *qbe_store_type(IrType type) {
  if (type.kind == IR_TYPE_INT && type.size == 1) return "b";
  if (type.kind == IR_TYPE_INT && type.size == 2) return "h";

  return qbe_base_type(type);
}

// A narrow integer also names its sign, which decides how it is extended.
static const char *qbe_ext_type(IrType type) {
  if (type.kind == IR_TYPE_INT && type.size == 1) return type.is_signed ? "sb" : "ub";
  if (type.kind == IR_TYPE_INT && type.size == 2) return type.is_signed ? "sh" : "uh";

  return qbe_base_type(type);
}

// An aggregate crosses a call as `:name`; the result is valid until the next call.
static const char *qbe_abi_type(const IrModule *module, IrType type) {
  static char agg_type[32];

  if (type.kind != IR_TYPE_AGG) return qbe_ext_type(type);

  snprintf(agg_type, sizeof(agg_type), ":%s", module->aggregates[type.agg.id].name);
  return agg_type;
}

// Aggregates and data

// Writes `type :name = align N { ... }` for every aggregate.
static void qbe_write_aggregates(FILE *file, const IrModule *module) {
  for (size_t i = 0; i < da_len(module->aggregates); i++) {
    const IrAggregate *agg = &module->aggregates[i];

    fprintf(file, "type :%s = align %u { ", agg->name, agg->alignment);

    for (size_t j = 0; j < da_len(agg->fields); j++) {
      if (j > 0) fprintf(file, ", ");

      IrAggField *field = &agg->fields[j];

      if (field->type.kind == IR_TYPE_AGG) {
        fprintf(file, ":%s ", module->aggregates[field->type.agg.id].name);
      } else {
        fprintf(file, "%s ", qbe_store_type(field->type));
      }

      fprintf(file, "%u", field->count);
    }

    fprintf(file, " }\n");
  }
}

// A shorter run of zeros takes less text as bytes than as an item of its own
#define QBE_MIN_ZERO_RUN 8

static uint32_t qbe_zero_run(const uint8_t *bytes, uint32_t start, uint32_t end) {
  uint32_t i = start;
  while (i < end && bytes[i] == 0)
    i++;

  return i - start;
}

// Long runs of zeros are written as `z N`.
static void qbe_write_bytes(FILE *file, const uint8_t *bytes, uint32_t start, uint32_t end) {
  uint32_t i = start;

  while (i < end) {
    uint32_t zeros = qbe_zero_run(bytes, i, end);
    if (zeros >= QBE_MIN_ZERO_RUN) {
      fprintf(file, "z %u, ", zeros);
      i += zeros;
      continue;
    }

    fprintf(file, "b ");
    do {
      fprintf(file, "%d ", bytes[i++]);
    } while (i < end && qbe_zero_run(bytes, i, end) < QBE_MIN_ZERO_RUN);
    fprintf(file, ", ");
  }
}

// Writes `data $name = align N { ... }` for every data item: its bytes and addresses, or `z SIZE` when it is zeroed.
static void qbe_write_data(FILE *file, const IrModule *module) {
  for (size_t i = 0; i < da_len(module->data); i++) {
    const IrData *data = &module->data[i];

    if (data->is_extern) continue;

    fprintf(file, "data $%s = align %u { ", data->name, data->alignment);

    if (data->bytes == NULL) {
      fprintf(file, "z %u ", data->size);
    } else {
      uint32_t written = 0;
      for (size_t j = 0; j < da_len(data->relocs); j++) {
        IrReloc reloc = data->relocs[j];
        qbe_write_bytes(file, data->bytes, written, reloc.offset);
        fprintf(file, "l $%s, ", module->data[reloc.target.id].name);
        written = reloc.offset + 8;
      }
      qbe_write_bytes(file, data->bytes, written, data->size);
    }

    fprintf(file, "}\n");
  }
}

// Functions and instructions

// The columns of the opcode tables, for operations whose mnemonic depends on the type.
typedef enum {
  QBE_KIND_UNSIGNED,
  QBE_KIND_SIGNED,
  QBE_KIND_FLOAT,
} QbeKind;

// Pointers and aggregates (their address) are unsigned.
static QbeKind qbe_kind(IrType type) {
  assert(type.kind != IR_TYPE_NONE && "operation on a register without a type");

  if (type.kind == IR_TYPE_FLOAT) return QBE_KIND_FLOAT;
  return type.is_signed ? QBE_KIND_SIGNED : QBE_KIND_UNSIGNED;
}

// A narrow result is extended afterwards by `qbe_write_result_ext`.
static void qbe_write_instr(FILE *file, const IrModule *module, const IrFunction *func, IrInstr instr) {
  // An unused register is register 0, whose type is void
  IrType result_type = func->reg_types[instr.result.id];
  IrType arg_type = func->reg_types[instr.arg1.id];

  switch (instr.op) {
  case IR_OP_NONE:
    fprintf(file, "\n");
    return;

  // Define a register from a constant or another register
  case IR_OP_LOAD_INT: {
    const char *base_type = qbe_base_type(result_type);
    fprintf(file, "  %%r%u =%s copy %ld\n", instr.result.id, base_type, instr.int_lit);
    return;
  }

  case IR_OP_LOAD_FLOAT: {
    const char *base_type = qbe_base_type(result_type);
    fprintf(file, "  %%r%u =%s copy %s_%.17g\n", instr.result.id, base_type, base_type, instr.float_lit);
    return;
  }

  case IR_OP_GLOBAL_ADDR: {
    const char *base_type = qbe_base_type(result_type);
    const char *name = module->data[instr.data.id].name;
    fprintf(file, "  %%r%u =%s copy $%s\n", instr.result.id, base_type, name);
    return;
  }

  // Truncation is a copy: the narrower register keeps the low bits
  case IR_OP_COPY:
  case IR_OP_TRUNC: {
    const char *base_type = qbe_base_type(result_type);
    fprintf(file, "  %%r%u =%s copy %%r%u\n", instr.result.id, base_type, instr.arg1.id);
    return;
  }

  // Memory
  case IR_OP_ALLOC: {
    // QBE only has alloc4, alloc8 and alloc16, so a smaller alignment is rounded up to 4
    uint32_t alignment = instr.alloc.alignment <= 4 ? 4 : instr.alloc.alignment <= 8 ? 8 : 16;
    fprintf(file, "  %%r%u =l alloc%u %u\n", instr.result.id, alignment, instr.alloc.size);
    return;
  }
  case IR_OP_LOAD:
    assert(result_type.kind != IR_TYPE_NONE && result_type.kind != IR_TYPE_AGG &&
           "load of a value without a scalar type");

    fprintf(file,
            "  %%r%u =%s load%s %%r%u\n",
            instr.result.id,
            qbe_base_type(result_type),
            qbe_ext_type(result_type),
            instr.arg1.id);
    return;
  case IR_OP_STORE: {
    const char *store_type = qbe_store_type(arg_type);
    fprintf(file, "  store%s %%r%u, %%r%u\n", store_type, instr.arg1.id, instr.arg2.id);
    return;
  }
  case IR_OP_MEMCPY:
    fprintf(file, "  blit %%r%u, %%r%u, %ld\n", instr.arg1.id, instr.arg2.id, instr.int_lit);
    return;

  // Unary arithmetic and logic
  case IR_OP_NEGATE:
    fprintf(file, "  %%r%u =%s neg %%r%u\n", instr.result.id, qbe_base_type(result_type), instr.arg1.id);
    return;

  case IR_OP_NOT:
  case IR_OP_BIT_NOT: {
    // `!` flips the one bit of a bool, `~` every bit
    int mask = instr.op == IR_OP_NOT ? 1 : -1;
    fprintf(file, "  %%r%u =%s xor %%r%u, %d\n", instr.result.id, qbe_base_type(result_type), instr.arg1.id, mask);
    return;
  }

  // Binary arithmetic, bitwise operations and shifts
  case IR_OP_ADD:
  case IR_OP_SUB:
  case IR_OP_MUL:
  case IR_OP_DIV:
  case IR_OP_MOD:
  case IR_OP_BIT_OR:
  case IR_OP_BIT_XOR:
  case IR_OP_BIT_AND:
  case IR_OP_SHL:
  case IR_OP_SHR: {
    // Only the first four have a float form
    static const char *op_names[][3] = {
      [IR_OP_ADD] = {[QBE_KIND_UNSIGNED] = "add", [QBE_KIND_SIGNED] = "add", [QBE_KIND_FLOAT] = "add"},
      [IR_OP_SUB] = {[QBE_KIND_UNSIGNED] = "sub", [QBE_KIND_SIGNED] = "sub", [QBE_KIND_FLOAT] = "sub"},
      [IR_OP_MUL] = {[QBE_KIND_UNSIGNED] = "mul", [QBE_KIND_SIGNED] = "mul", [QBE_KIND_FLOAT] = "mul"},
      [IR_OP_DIV] = {[QBE_KIND_UNSIGNED] = "udiv", [QBE_KIND_SIGNED] = "div", [QBE_KIND_FLOAT] = "div"},
      [IR_OP_MOD] = {[QBE_KIND_UNSIGNED] = "urem", [QBE_KIND_SIGNED] = "rem"},
      [IR_OP_BIT_OR] = {[QBE_KIND_UNSIGNED] = "or", [QBE_KIND_SIGNED] = "or"},
      [IR_OP_BIT_XOR] = {[QBE_KIND_UNSIGNED] = "xor", [QBE_KIND_SIGNED] = "xor"},
      [IR_OP_BIT_AND] = {[QBE_KIND_UNSIGNED] = "and", [QBE_KIND_SIGNED] = "and"},
      [IR_OP_SHL] = {[QBE_KIND_UNSIGNED] = "shl", [QBE_KIND_SIGNED] = "shl"},
      [IR_OP_SHR] = {[QBE_KIND_UNSIGNED] = "shr", [QBE_KIND_SIGNED] = "sar"},
    };

    const char *op_name = op_names[instr.op][qbe_kind(arg_type)];
    assert(op_name && "qbe_write_instr: integer operation on a float");

    fprintf(file,
            "  %%r%u =%s %s %%r%u, %%r%u\n",
            instr.result.id,
            qbe_base_type(result_type),
            op_name,
            instr.arg1.id,
            instr.arg2.id);
    return;
  }

  // Comparisons; the result is a bool
  case IR_OP_CMP_EQ:
  case IR_OP_CMP_NE:
  case IR_OP_CMP_LT:
  case IR_OP_CMP_GT:
  case IR_OP_CMP_LE:
  case IR_OP_CMP_GE: {
    static const char *op_names[][3] = {
      [IR_OP_CMP_EQ] = {[QBE_KIND_UNSIGNED] = "ceq", [QBE_KIND_SIGNED] = "ceq", [QBE_KIND_FLOAT] = "ceq"},
      [IR_OP_CMP_NE] = {[QBE_KIND_UNSIGNED] = "cne", [QBE_KIND_SIGNED] = "cne", [QBE_KIND_FLOAT] = "cne"},
      [IR_OP_CMP_LT] = {[QBE_KIND_UNSIGNED] = "cult", [QBE_KIND_SIGNED] = "cslt", [QBE_KIND_FLOAT] = "clt"},
      [IR_OP_CMP_GT] = {[QBE_KIND_UNSIGNED] = "cugt", [QBE_KIND_SIGNED] = "csgt", [QBE_KIND_FLOAT] = "cgt"},
      [IR_OP_CMP_LE] = {[QBE_KIND_UNSIGNED] = "cule", [QBE_KIND_SIGNED] = "csle", [QBE_KIND_FLOAT] = "cle"},
      [IR_OP_CMP_GE] = {[QBE_KIND_UNSIGNED] = "cuge", [QBE_KIND_SIGNED] = "csge", [QBE_KIND_FLOAT] = "cge"},
    };

    const char *op_type = qbe_base_type(arg_type);
    const char *cmp_name = op_names[instr.op][qbe_kind(arg_type)];

    fprintf(file, "  %%r%u =w %s%s %%r%u, %%r%u\n", instr.result.id, cmp_name, op_type, instr.arg1.id, instr.arg2.id);
    return;
  }

  // Conversions between integer and float
  case IR_OP_ITOF: {
    const char *to_type = qbe_base_type(result_type);
    const char *from_type = qbe_base_type(arg_type);

    const char sign_char = arg_type.is_signed ? 's' : 'u';

    fprintf(file, "  %%r%u =%s %c%stof %%r%u\n", instr.result.id, to_type, sign_char, from_type, instr.arg1.id);
    return;
  }
  case IR_OP_FTOI: {
    const char *to_type = qbe_base_type(result_type);
    const char *from_type = qbe_base_type(arg_type);

    const char sign_char = result_type.is_signed ? 's' : 'u';

    fprintf(file, "  %%r%u =%s %sto%ci %%r%u\n", instr.result.id, to_type, from_type, sign_char, instr.arg1.id);
    return;
  }

  // Conversions that change the width of an integer
  case IR_OP_SEXT:
  case IR_OP_ZEXT: {
    const char *to_type = qbe_base_type(result_type);
    const char *from_type = qbe_base_type(arg_type);
    char sign_char = instr.op == IR_OP_SEXT ? 's' : 'u';

    fprintf(file, "  %%r%u =%s ext%c%s %%r%u\n", instr.result.id, to_type, sign_char, from_type, instr.arg1.id);
    return;
  }

  // Conversions that change the width of a float
  case IR_OP_FEXT:
    fprintf(file, "  %%r%u =d exts %%r%u\n", instr.result.id, instr.arg1.id);
    return;
  case IR_OP_FTRUNC:
    fprintf(file, "  %%r%u =s truncd %%r%u\n", instr.result.id, instr.arg1.id);
    return;

  // Control flow within a function
  case IR_OP_LABEL:
    fprintf(file, "@l%u\n", instr.target.id);
    return;

  case IR_OP_JUMP:
    fprintf(file, "  jmp @l%u\n", instr.target.id);
    return;

  case IR_OP_JNZ:
    fprintf(file, "  jnz %%r%u, @l%u, @l%u\n", instr.arg1.id, instr.target_true.id, instr.target_false.id);
    return;

  // Calls and returns
  case IR_OP_CALL:
    if (ir_type_is_void(result_type)) {
      fprintf(file, "  call $%s(", instr.call.callee);
    } else {
      fprintf(file, "  %%r%u =%s call $%s(", instr.result.id, qbe_abi_type(module, result_type), instr.call.callee);
    }

    for (uint32_t i = 0; i < instr.call.arg_count; i++) {
      if (i > 0) fprintf(file, ", ");
      if (instr.call.is_variadic && i == instr.call.fixed_count) fprintf(file, "..., ");

      IrReg arg = instr.call.args[i];
      fprintf(file, "%s %%r%u", qbe_abi_type(module, func->reg_types[arg.id]), arg.id);
    }

    if (instr.call.is_variadic && instr.call.arg_count == instr.call.fixed_count) fprintf(file, ", ...");

    fprintf(file, ")\n");
    return;

  case IR_OP_RETURN:
    if (instr.arg1.id == IR_NULL_REG.id) {
      fprintf(file, "  ret\n");
    } else {
      fprintf(file, "  ret %%r%u\n", instr.arg1.id);
    }
    return;

  case IR_OP_TRAP:
    fprintf(file, "  hlt\n");
    return;
  }

  UNREACHABLE("qbe_write_instr: unhandled IR opcode");
}

// QBE has no registers narrower than a word, so an 8- or 16-bit result can have garbage above it.
static void qbe_write_result_ext(FILE *file, const IrFunction *func, IrInstr instr) {
  switch (instr.op) {
  case IR_OP_NEGATE:
  case IR_OP_BIT_NOT:
  case IR_OP_ADD:
  case IR_OP_SUB:
  case IR_OP_MUL:
  case IR_OP_DIV:
  case IR_OP_SHL:
  case IR_OP_FTOI:
  case IR_OP_TRUNC:
    break;

  case IR_OP_NONE:
  case IR_OP_LOAD_INT:
  case IR_OP_LOAD_FLOAT:
  case IR_OP_GLOBAL_ADDR:
  case IR_OP_COPY:
  case IR_OP_ALLOC:
  case IR_OP_LOAD:
  case IR_OP_STORE:
  case IR_OP_MEMCPY:
  case IR_OP_NOT:
  case IR_OP_MOD:
  case IR_OP_CMP_EQ:
  case IR_OP_CMP_NE:
  case IR_OP_CMP_LT:
  case IR_OP_CMP_GT:
  case IR_OP_CMP_LE:
  case IR_OP_CMP_GE:
  case IR_OP_BIT_OR:
  case IR_OP_BIT_XOR:
  case IR_OP_BIT_AND:
  case IR_OP_SHR:
  case IR_OP_ITOF:
  case IR_OP_SEXT:
  case IR_OP_ZEXT:
  case IR_OP_FEXT:
  case IR_OP_FTRUNC:
  case IR_OP_LABEL:
  case IR_OP_JUMP:
  case IR_OP_JNZ:
  case IR_OP_CALL:
  case IR_OP_RETURN:
  case IR_OP_TRAP:
    return;
  }

  IrType result_type = func->reg_types[instr.result.id];
  if (result_type.kind != IR_TYPE_INT || result_type.size >= 4) return;

  fprintf(file, "  %%r%u =w ext%s %%r%u\n", instr.result.id, qbe_ext_type(result_type), instr.result.id);
}

static void qbe_write_function(FILE *file, const IrModule *module, const IrFunction *func) {
  fprintf(file, "export function ");

  if (!ir_type_is_void(func->return_type)) {
    fprintf(file, "%s ", qbe_abi_type(module, func->return_type));
  }

  fprintf(file, "$%s(", func->name);

  for (uint32_t i = 0; i < func->param_count; i++) {
    IrReg param = func->params[i];

    if (i > 0) fprintf(file, ", ");
    fprintf(file, "%s %%r%u", qbe_abi_type(module, func->reg_types[param.id]), param.id);
  }

  fprintf(file, ") {\n@start\n");

  for (size_t i = 0; i < da_len(func->instrs); i++) {
    qbe_write_instr(file, module, func, func->instrs[i]);
    qbe_write_result_ext(file, func, func->instrs[i]);
  }

  fprintf(file, "}\n");
}

// QBE generation public functions

bool gen_qbe(const char *filename, const IrModule *module) {
  FILE *file = fopen(filename, "w");
  if (!file) {
    fprintf(stderr, "Failed to open file '%s' for writing.\n", filename);
    return false;
  }

  fprintf(file, "# Generated QBE IR\n");

  qbe_write_aggregates(file, module);
  qbe_write_data(file, module);

  for (size_t i = 0; i < da_len(module->functions); i++) {
    qbe_write_function(file, module, &module->functions[i]);
  }

  return fclose(file) == 0;
}

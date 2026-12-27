#include "compiler.h"

#include <getopt.h>
#include <stdio.h>

static int usage(const char *program_name) {
  fprintf(stderr,
          "Usage: %s [options] <input.mh>\n"
          "\n"
          "Options:\n"
          "  -o <file>  write the output to <file> (default: out.ssa)\n"
          "  --ast      print the syntax tree as it was parsed\n"
          "  --ir       print the intermediate representation\n",
          program_name);
  return 2;
}

int main(int argc, char **argv) {
  static const struct option long_options[] = {
    {"ast", no_argument, NULL, 'a'},
    {"ir", no_argument, NULL, 'i'},
    {0},
  };

  CompileOptions options = {.output_path = "out.ssa"};

  int option;
  while ((option = getopt_long(argc, argv, "o:", long_options, NULL)) != -1) {
    switch (option) {
    case 'o':
      options.output_path = optarg;
      break;
    case 'a':
      options.print_ast = true;
      break;
    case 'i':
      options.print_ir = true;
      break;
    default:
      return usage(argv[0]); // getopt_long has reported the option
    }
  }

  // getopt_long moves the input path behind the options
  if (argc - optind != 1) return usage(argv[0]);
  options.input_path = argv[optind];

  return compile_file(&options) ? 0 : 1;
}

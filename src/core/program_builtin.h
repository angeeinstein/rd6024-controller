// The example programs built into the firmware (programs/*.json, embedded as text by
// tools/gen_programs.py into programs_builtin.inc). The API lists them as "builtin:<id>"; they run
// like any saved program. Their text is parsed and validated with the core like every other
// program (test_host/test_program.cpp checks each one).
//
// Pure: no heap, no I/O.
#pragma once

#include <cstddef>

namespace rdc {

size_t builtin_program_count();
// The file name without ".json" ("soft-start-12v"), sorted; nullptr for k out of range.
const char* builtin_program_id(size_t k);
// The JSON text as in the file (LF line ends) and its length; nullptr for k out of range.
const char* builtin_program_json(size_t k, size_t* len);
// The index of the program with this id (without the "builtin:" prefix), or -1.
int find_builtin_program(const char* id);

}  // namespace rdc

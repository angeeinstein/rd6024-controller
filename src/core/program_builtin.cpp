#include "program_builtin.h"

#include <cstring>

namespace rdc {

namespace builtin_programs {
#include "programs_builtin.inc"
}  // namespace builtin_programs

size_t builtin_program_count() { return builtin_programs::kCount; }

const char* builtin_program_id(size_t k) { return k < builtin_programs::kCount ? builtin_programs::kIds[k] : nullptr; }

const char* builtin_program_json(size_t k, size_t* len) {
  if (k >= builtin_programs::kCount) return nullptr;
  if (len != nullptr) *len = builtin_programs::kLengths[k];
  return builtin_programs::kTexts[k];
}

int find_builtin_program(const char* id) {
  if (id == nullptr) return -1;
  for (size_t k = 0; k < builtin_programs::kCount; ++k)
    if (std::strcmp(builtin_programs::kIds[k], id) == 0) return static_cast<int>(k);
  return -1;
}

}  // namespace rdc

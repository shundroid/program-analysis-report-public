#pragma once

#include "witness.h"
#include <cstdint> // IWYU pragma: keep
#include "llvm/Support/Error.h"

llvm::Expected<std::vector<WitnessCallPosition>> readWitnesses(const char *path);

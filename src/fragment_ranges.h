#pragma once

#include "source_index.h"

namespace callgraph {
using SelectedDeclarations = std::map<SourceLineRange, Ranges>;

void collectFragmentRanges(const SourceIndex &index,
                           SelectedDeclarations selected,
                           Names requiredFields,
                           const Names &receiverProviders,
                           SourceFragment &fragment);
} // namespace callgraph

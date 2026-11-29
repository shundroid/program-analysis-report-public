#pragma once

#include <cstddef>
#include <string>
#include <tuple>
#include <vector>

struct CodePosition {
    std::string file;
    std::string function;
    unsigned line;
    unsigned column;

    bool operator<(const CodePosition &other) const {
        return std::tie(file, line, column, function) <
               std::tie(other.file, other.line, other.column, other.function);
    }
};

struct WitnessCallPosition {
    CodePosition indirectCallLocation;
    // Decomposition uses the union of source locations from all witness paths.
    std::vector<CodePosition> positions;
    std::size_t targetsWithoutPaths = 0;
    std::size_t truncatedTargets = 0;
};

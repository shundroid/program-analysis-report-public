#pragma once

#include "witness.h"
#include <cstdint> // IWYU pragma: keep
#include "llvm/Support/Error.h"

#include <cstddef>
#include <filesystem>
#include <optional>

namespace clang::tooling {
class CompilationDatabase;
}

struct SourceLineRange {
    // Inclusive physical line numbers in a canonical project file.
    std::string file;
    unsigned first;
    unsigned last;

    bool operator<(const SourceLineRange &other) const {
        return std::tie(file, first, last) < std::tie(other.file, other.first, other.last);
    }
};

struct CallArgumentOmission {
    // One-based source coordinates between the two call parentheses.
    unsigned firstLine;
    unsigned firstColumn;
    unsigned lastLine;
    unsigned lastColumn;
    unsigned count;
};

struct SourceFragment {
    CodePosition site;
    std::vector<SourceLineRange> ranges;
    std::vector<CodePosition> unmapped;
    std::size_t targetsWithoutPaths = 0;
    std::size_t truncatedTargets = 0;
    std::size_t lines = 0;
    bool marked = false;
    std::optional<CallArgumentOmission> arguments;
    std::optional<unsigned> inlineMarkerColumn;
};

// The root is canonical. The result contains one fragment per site in input order.
llvm::Expected<std::vector<SourceFragment>>
decompose(const std::filesystem::path &root,
          const clang::tooling::CompilationDatabase &commands,
          const std::vector<WitnessCallPosition> &sites);

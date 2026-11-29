#pragma once

#include "source_index.h"

namespace callgraph {
struct SliceRequest {
    SourceLineRange function;
    std::string translationUnit;
    SourceLines anchors;
    Ranges retained;
    std::optional<CodePosition> query;
    std::optional<CallArgumentOmission> arguments;
    Names receiverProviders;
};

llvm::Error backwardSlice(const std::filesystem::path &root,
                          const clang::tooling::CompilationDatabase &commands,
                          std::vector<SliceRequest> &requests);
} // namespace callgraph

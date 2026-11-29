#pragma once

#include "clang/Basic/SourceManager.h"
#include "clang/Tooling/Tooling.h"

namespace callgraph {
inline clang::SourceLocation macroArgumentSpelling(clang::SourceLocation loc,
                                                   const clang::SourceManager &sm) {
    if (!sm.isMacroArgExpansion(loc))
        return {};
    const auto spelling = sm.getSpellingLoc(loc);
    return sm.getFileID(spelling) == sm.getFileID(sm.getExpansionLoc(loc)) ? spelling
                                                                         : clang::SourceLocation{};
}

inline void configureSourceTool(clang::tooling::ClangTool &tool) {
    using namespace clang::tooling;
    tool.appendArgumentsAdjuster(getClangStripOutputAdjuster());
    tool.appendArgumentsAdjuster(getClangStripDependencyFileAdjuster());
    tool.appendArgumentsAdjuster(getClangSyntaxOnlyAdjuster());
    tool.appendArgumentsAdjuster(getInsertArgumentAdjuster(
        {"-resource-dir=" CLANG_RESOURCE_DIR, "-Wno-error"}, ArgumentInsertPosition::END));
}
} // namespace callgraph

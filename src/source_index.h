#pragma once

#include "decompose.h"

#include <map>
#include <set>

namespace clang {
class NamedDecl;
class SourceManager;
class SourceRange;
}

namespace callgraph {

using Names = std::set<std::string>;
using SourceLines = std::set<unsigned>;
using Ranges = std::set<SourceLineRange>;

struct IndirectCall {
    unsigned line;
    unsigned column;
    Names receiverFields;
};

struct InitializerField {
    std::string key;
    SourceLineRange range;
};

struct NamedInitializer {
    std::string record;
    SourceLineRange opening;
    SourceLineRange closing;
    std::vector<InitializerField> fields;
};

struct Declaration {
    std::string name;
    std::string key;
    std::map<std::string, SourceLines> referenceUses;
    std::map<std::string, SourceLines> calls;
    std::map<std::string, SourceLines> fieldWrites;
    std::map<std::string, SourceLines> fieldUses;
    std::map<std::string, SourceLines> layoutUses;
    SourceLines returns;
    std::vector<IndirectCall> indirect;
    std::map<std::string, SourceLineRange> fields;
    std::optional<NamedInitializer> initializer;
    std::string translationUnit;
    bool shared = false;
    bool global = false;
    bool isFunction = false;
};

struct SourceIndex {
    std::filesystem::path root;
    std::map<SourceLineRange, Declaration> declarations;
    std::map<SourceLineRange, Ranges> macroDefinitions;
};

std::optional<SourceLineRange> sourceRange(clang::SourceRange range,
                                           const clang::SourceManager &sm,
                                           const std::filesystem::path &root);

std::string canonicalPath(const std::filesystem::path &path);
std::string declKey(const clang::NamedDecl *decl, const clang::SourceManager &sm);

llvm::Expected<SourceIndex> indexSource(const std::filesystem::path &root,
                                       const clang::tooling::CompilationDatabase &commands);

} // namespace callgraph

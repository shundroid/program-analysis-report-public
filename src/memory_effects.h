#pragma once

#include <set>
#include <utility>
#include <vector>

namespace clang {
class ASTContext;
class CallExpr;
class FieldDecl;
class FunctionDecl;
class RecordDecl;
class Stmt;
class ValueDecl;
}

namespace callgraph {

using DeclSet = std::set<const clang::ValueDecl *>;

struct MemoryRegion {
    // A concrete object is known for accesses such as object.member.
    // Pointer-based accesses use the pointee record and a path through its fields.
    const clang::ValueDecl *object = nullptr;
    const clang::RecordDecl *record = nullptr;
    std::vector<const clang::FieldDecl *> fields;
};

struct MemoryEffects {
    DeclSet reads;
    DeclSet writes;
    DeclSet addressesTaken;
    DeclSet receiverBases;
    std::set<const clang::FunctionDecl *> receiverCalls;
    std::vector<std::pair<const clang::ValueDecl *, const clang::FunctionDecl *>> pointerDefinitions;
    std::vector<MemoryRegion> loads;
    std::vector<MemoryRegion> stores;
    bool opaqueEffect = false;
    bool readsUnknownMemory = false;
    bool hasJump = false;
};

MemoryEffects summarizeMemoryEffects(clang::Stmt &stmt, clang::ASTContext &context,
                                     const clang::CallExpr *query = nullptr);

bool mayOverlap(const MemoryRegion &left, const MemoryRegion &right);
bool initializesContainer(const MemoryRegion &container, const MemoryRegion &field);
} // namespace callgraph

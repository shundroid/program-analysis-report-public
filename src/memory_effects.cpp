#include "memory_effects.h"
#include <cstdint> // IWYU pragma: keep
#include "clang/AST/Attr.h"
#include "clang/AST/RecursiveASTVisitor.h"

#include <algorithm>
#include <optional>

namespace callgraph {
namespace {
using namespace clang;

// Only straight-line helpers over local unsigned integers qualify. Calls
// with unknown effects can change memory or whether the query is reached.
bool totalScalarExpression(const Expr *expr, const DeclSet &available, const ASTContext &context) {
    expr = expr->IgnoreParens();
    if (isa<IntegerLiteral>(expr))
        return true;
    if (const auto *ref = dyn_cast<DeclRefExpr>(expr))
        return available.count(ref->getDecl());
    if (const auto *cast = dyn_cast<CastExpr>(expr))
        return cast->getType()->isIntegerType() &&
               totalScalarExpression(cast->getSubExpr(), available, context);
    const auto *binary = dyn_cast<BinaryOperator>(expr);
    if (!binary || !binary->getType()->isUnsignedIntegerType())
        return false;
    switch (binary->getOpcode()) {
    case BO_Shl:
    case BO_Shr: {
        const auto *amount = dyn_cast<IntegerLiteral>(binary->getRHS()->IgnoreParenImpCasts());
        if (!amount || !amount->getValue().ult(context.getIntWidth(binary->getType())))
            return false;
        break;
    }
    case BO_Add:
    case BO_Sub:
    case BO_Mul:
    case BO_And:
    case BO_Or:
    case BO_Xor:
        break;
    default:
        return false;
    }
    return totalScalarExpression(binary->getLHS(), available, context) &&
           totalScalarExpression(binary->getRHS(), available, context);
}

bool isTotalScalarHelper(const FunctionDecl *function, const ASTContext &context) {
    if (!function || function->hasExternalFormalLinkage() || function->isVariadic())
        return false;
    const auto *body = dyn_cast_or_null<CompoundStmt>(function->getBody());
    if (!body || body->body_empty() || !function->getReturnType()->isUnsignedIntegerType())
        return false;
    DeclSet available;
    for (const auto *parameter : function->parameters()) {
        if (!parameter->getType()->isUnsignedIntegerType() || parameter->getType().isVolatileQualified())
            return false;
        available.insert(parameter);
    }
    for (const auto *stmt : body->body()) {
        if (const auto *ret = dyn_cast<ReturnStmt>(stmt)) {
            return stmt == body->body_back() && ret->getRetValue() &&
                   totalScalarExpression(ret->getRetValue(), available, context);
        }
        const auto *decl = dyn_cast<DeclStmt>(stmt);
        if (!decl)
            return false;
        for (const auto *item : decl->decls()) {
            const auto *var = dyn_cast<VarDecl>(item);
            if (!var || !var->hasLocalStorage() || !var->getType()->isUnsignedIntegerType() ||
                var->getType().isVolatileQualified() || !var->hasInit() ||
                !totalScalarExpression(var->getInit(), available, context))
                return false;
            available.insert(var);
        }
    }
    return false;
}

const RecordDecl *recordType(QualType type) {
    if (type.isNull())
        return nullptr;
    if (const auto *record = type->getAs<RecordType>())
        return llvm::cast<RecordDecl>(record->getDecl()->getCanonicalDecl());
    return nullptr;
}

std::optional<MemoryRegion> regionOf(const Expr *expr);

std::optional<MemoryRegion> pointeeRegion(const Expr *expr) {
    const auto *record = recordType(expr->getType()->getPointeeType());
    const auto *base = expr->IgnoreParenImpCasts();
    if (const auto *address = dyn_cast<UnaryOperator>(base);
        address && address->getOpcode() == UO_AddrOf)
        return regionOf(address->getSubExpr());
    if (record && isa<DeclRefExpr, MemberExpr>(base))
        return MemoryRegion{nullptr, record, {}};
    return std::nullopt;
}

std::optional<MemoryRegion> regionOf(const Expr *expr) {
    expr = expr->IgnoreParenImpCasts();
    if (const auto *member = dyn_cast<MemberExpr>(expr)) {
        const auto *field = dyn_cast<FieldDecl>(member->getMemberDecl());
        if (!field || field->getParent()->isUnion() || field->isBitField())
            return std::nullopt;
        auto parent = member->isArrow() ? pointeeRegion(member->getBase())
                                        : regionOf(member->getBase());
        if (parent)
            parent->fields.push_back(field->getCanonicalDecl());
        return parent;
    }
    if (const auto *ref = dyn_cast<DeclRefExpr>(expr)) {
        if (const auto *record = recordType(ref->getType()))
            return MemoryRegion{cast<ValueDecl>(ref->getDecl()->getCanonicalDecl()), record, {}};
    }
    if (const auto *deref = dyn_cast<UnaryOperator>(expr);
        deref && deref->getOpcode() == UO_Deref)
        return pointeeRegion(deref->getSubExpr());
    return std::nullopt;
}

QualType leafType(const MemoryRegion &region) {
    return region.fields.empty() ? region.record->getTypeForDecl()->getCanonicalTypeInternal()
                                 : region.fields.back()->getType();
}

bool containsRecord(QualType type, const RecordDecl *needle) {
    if (const auto *array = dyn_cast<ArrayType>(type.getCanonicalType().getTypePtr()))
        return containsRecord(array->getElementType(), needle);
    const auto *record = recordType(type);
    if (!record)
        return false;
    if (record == needle)
        return true;
    const auto *definition = record->getDefinition();
    return definition && std::any_of(definition->field_begin(), definition->field_end(),
                                    [&](const FieldDecl *field) {
                                        return containsRecord(field->getType(), needle);
                                    });
}

// A record pointer can address a nested record inside another object. Compare
// paths from every matching subobject, keeping whole-record copies as prefixes.
bool pathsOverlap(const MemoryRegion &outer, const MemoryRegion &inner) {
    for (std::size_t i = 0; i <= outer.fields.size(); ++i) {
        const auto *record = i == 0 ? outer.record : recordType(outer.fields[i - 1]->getType());
        if (record != inner.record)
            continue;
        const auto count = std::min(outer.fields.size() - i, inner.fields.size());
        if (std::equal(outer.fields.begin() + i, outer.fields.begin() + i + count,
                       inner.fields.begin()))
            return true;
    }
    return containsRecord(leafType(outer), inner.record);
}

std::optional<MemoryRegion> snprintfDestination(const CallExpr &call, ASTContext &context) {
    const auto *callee = call.getDirectCallee();
    if (!callee || !callee->getIdentifier() || callee->getName() != "snprintf" ||
        !callee->hasExternalFormalLinkage() || callee->hasBody() ||
        !callee->isVariadic() || callee->getNumParams() != 3 || call.getNumArgs() < 3)
        return std::nullopt;
    const auto *format = callee->getAttr<FormatAttr>();
    if (!format || format->getType()->getName() != "printf" ||
        format->getFormatIdx() != 3 || format->getFirstArg() != 4)
        return std::nullopt;
    // Under the printf contract, well-defined integer-only variadic arguments
    // cannot be used for pointer reads or %n writes. A dynamic format can
    // still read memory, so retain that dependency if the output is needed.
    for (unsigned i = 3; i < call.getNumArgs(); ++i) {
        if (!call.getArg(i)->getType()->isIntegerType())
            return std::nullopt;
    }
    const auto *buffer = call.getArg(0)->IgnoreParenImpCasts();
    const auto *array = context.getAsConstantArrayType(buffer->getType());
    Expr::EvalResult size;
    if (!array || !array->getElementType()->isCharType() ||
        array->getElementType().isVolatileQualified() ||
        !call.getArg(1)->EvaluateAsInt(size, context) || size.Val.getInt().isNegative() ||
        size.Val.getInt().getLimitedValue() > array->getSize().getLimitedValue())
        return std::nullopt;
    return regionOf(buffer);
}

const FunctionDecl *pointerReturningCall(const Expr *value) {
    if (!value)
        return nullptr;
    const auto *call = dyn_cast<CallExpr>(value->IgnoreParenCasts());
    return call && call->getType()->isPointerType() ? call->getDirectCallee() : nullptr;
}

class StatementFacts : public RecursiveASTVisitor<StatementFacts> {
    ASTContext &context;
    MemoryEffects facts;
    const CallExpr *query;

    void recordPointerDefinition(const VarDecl *variable, const Expr *value) {
        if (variable && variable->hasLocalStorage() && variable->getType()->isPointerType()) {
            if (const auto *callee = pointerReturningCall(value))
                facts.pointerDefinitions.emplace_back(variable, callee);
        }
    }

    void addRead(const Expr *source) {
        source = source->IgnoreParenImpCasts();
        if (auto region = regionOf(source))
            facts.loads.push_back(std::move(*region));
        else if (!isa<DeclRefExpr>(source))
            facts.readsUnknownMemory = true;
    }

    void addWrite(const Expr *destination) {
        destination = destination->IgnoreParenImpCasts();
        if (!destination->getType().isVolatileQualified()) {
            if (const auto *ref = dyn_cast<DeclRefExpr>(destination)) {
                if (const auto *var = dyn_cast<VarDecl>(ref->getDecl()); var && var->hasLocalStorage()) {
                    facts.writes.insert(var);
                    if (auto region = regionOf(destination))
                        facts.stores.push_back(std::move(*region));
                    return;
                }
            }
            if (auto region = regionOf(destination)) {
                facts.stores.push_back(std::move(*region));
                return;
            }
        }
        facts.opaqueEffect = true;
    }

public:
    StatementFacts(ASTContext &context, const CallExpr *query) : context(context), query(query) {}

    MemoryEffects takeEffects() { return std::move(facts); }

    bool TraverseCallExpr(CallExpr *call) {
        // The query is the value of the callee expression before invocation.
        if (call == query)
            return TraverseStmt(call->getCallee());
        return RecursiveASTVisitor<StatementFacts>::TraverseCallExpr(call);
    }
    bool VisitDeclRefExpr(DeclRefExpr *expr) {
        facts.reads.insert(expr->getDecl());
        facts.opaqueEffect |= expr->getType().isVolatileQualified();
        return true;
    }
    bool VisitVarDecl(VarDecl *var) {
        facts.writes.insert(var);
        recordPointerDefinition(var, var->getInit());
        facts.opaqueEffect |= var->getType().isVolatileQualified();
        if (const auto *record = recordType(var->getType()))
            facts.stores.push_back({var, record, {}});
        return true;
    }
    bool VisitImplicitCastExpr(ImplicitCastExpr *expr) {
        // Taking an address visits its base expression, but does not read the
        // addressed member or the rest of its containing record.
        if (expr->getCastKind() == CK_LValueToRValue)
            addRead(expr->getSubExpr());
        return true;
    }
    bool VisitMemberExpr(MemberExpr *expr) {
        facts.opaqueEffect |= expr->getType().isVolatileQualified();
        if (expr->isArrow()) {
            const auto *base = expr->getBase();
            if (const auto *ref = dyn_cast<DeclRefExpr>(base->IgnoreParenCasts()))
                facts.receiverBases.insert(ref->getDecl());
            if (const auto *callee = pointerReturningCall(base))
                facts.receiverCalls.insert(callee);
        }
        return true;
    }
    bool VisitBinaryOperator(BinaryOperator *expr) {
        if (expr->isAssignmentOp())
            addWrite(expr->getLHS());
        if (expr->getOpcode() == BO_Assign) {
            if (const auto *ref = dyn_cast<DeclRefExpr>(expr->getLHS()->IgnoreParenImpCasts()))
                recordPointerDefinition(dyn_cast<VarDecl>(ref->getDecl()), expr->getRHS());
        }
        if (expr->isCompoundAssignmentOp())
            addRead(expr->getLHS());
        return true;
    }
    bool VisitUnaryOperator(UnaryOperator *expr) {
        if (expr->isIncrementDecrementOp()) {
            addWrite(expr->getSubExpr());
            addRead(expr->getSubExpr());
        }
        if (expr->getOpcode() == UO_AddrOf) {
            if (const auto *ref = dyn_cast<DeclRefExpr>(expr->getSubExpr()->IgnoreParenImpCasts()))
                facts.addressesTaken.insert(ref->getDecl());
        }
        return true;
    }
    bool VisitCallExpr(CallExpr *expr) {
        if (auto buffer = snprintfDestination(*expr, context)) {
            facts.stores.push_back(std::move(*buffer));
            facts.readsUnknownMemory = true;
        } else if (!isTotalScalarHelper(expr->getDirectCallee(), context)) {
            facts.opaqueEffect = true;
            facts.readsUnknownMemory = true;
        }
        return true;
    }
    bool VisitStmt(Stmt *stmt) {
        facts.opaqueEffect |= isa<ForStmt, WhileStmt, DoStmt, AsmStmt, AtomicExpr>(stmt);
        facts.hasJump |= isa<GotoStmt, IndirectGotoStmt, LabelStmt>(stmt);
        return true;
    }
};

} // namespace

MemoryEffects summarizeMemoryEffects(clang::Stmt &stmt, clang::ASTContext &context,
                                     const clang::CallExpr *query) {
    StatementFacts visitor(context, query);
    visitor.TraverseStmt(&stmt);
    return visitor.takeEffects();
}

bool mayOverlap(const MemoryRegion &left, const MemoryRegion &right) {
    if (left.object && right.object && left.object != right.object)
        return false;
    return pathsOverlap(left, right) || pathsOverlap(right, left);
}

bool initializesContainer(const MemoryRegion &container, const MemoryRegion &field) {
    return container.record == field.record && container.fields.size() < field.fields.size() &&
           mayOverlap(container, field);
}

} // namespace callgraph

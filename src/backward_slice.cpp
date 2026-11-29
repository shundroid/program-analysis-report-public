#include "backward_slice.h"
#include "memory_effects.h"
#include "source_tool.h"

#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Analysis/Analyses/Dominators.h"
#include "clang/Analysis/CFG.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Lex/Lexer.h"

#include <algorithm>
#include <unordered_map>

namespace callgraph {
namespace {
using namespace clang;
using StatementIDs = std::set<std::size_t>;

struct Statement {
    SourceLineRange range;
    Stmt *syntax;
    MemoryEffects effects;
};

void mapStatementTree(const Stmt *stmt, std::size_t owner,
                      std::unordered_map<const Stmt *, std::size_t> &owners) {
    owners.emplace(stmt, owner);
    for (const auto *child : stmt->children()) {
        if (child)
            mapStatementTree(child, owner, owners);
    }
}

struct StatementGraph {
    std::vector<Statement> statements;
    std::unordered_map<const Stmt *, std::size_t> owners;
    std::vector<StatementIDs> predecessors;
    std::vector<StatementIDs> controls;
    DeclSet addressesTaken;
    SourceLineRange opening;
    SourceLineRange closing;
};

// Collapse each CFG instruction to its enclosing statement. A compound
// control statement is one unit so the excerpt keeps its guards and scopes.
void connectStatements(StatementGraph &graph, CFG &cfg,
                       const std::unordered_map<const Stmt *, std::size_t> &owners) {
    std::vector<std::vector<std::size_t>> units(cfg.getNumBlockIDs());
    auto append = [&](const CFGBlock *block, const Stmt *stmt) {
        auto found = owners.find(stmt);
        if (found == owners.end())
            return;
        auto &ordered = units[block->getBlockID()];
        if (ordered.empty() || ordered.back() != found->second)
            ordered.push_back(found->second);
    };
    for (const auto *block : cfg) {
        for (const auto &element : *block) {
            if (auto stmt = element.getAs<CFGStmt>())
                append(block, stmt->getStmt());
        }
        append(block, block->getTerminatorStmt());
    }

    clang::ControlDependencyCalculator control(&cfg);
    for (auto *block : cfg) {
        const auto &ordered = units[block->getBlockID()];
        if (ordered.empty())
            continue;
        for (std::size_t i = 1; i < ordered.size(); ++i)
            graph.predecessors[ordered[i]].insert(ordered[i - 1]);

        // Empty CFG blocks still connect adjacent statements.
        std::vector<const CFGBlock *> pending(block->pred_begin(), block->pred_end());
        std::set<const CFGBlock *> visited;
        while (!pending.empty()) {
            const auto *previous = pending.back();
            pending.pop_back();
            if (!previous || !visited.insert(previous).second)
                continue;
            const auto &preceding = units[previous->getBlockID()];
            if (preceding.empty())
                pending.insert(pending.end(), previous->pred_begin(), previous->pred_end());
            else
                graph.predecessors[ordered.front()].insert(preceding.back());
        }

        for (const auto *controller : control.getControlDependencies(block)) {
            auto guard = owners.find(controller->getTerminatorStmt());
            if (guard != owners.end()) {
                for (auto id : ordered)
                    graph.controls[id].insert(guard->second);
            }
        }
    }
}

std::optional<StatementGraph> buildStatementGraph(const FunctionDecl &function,
                                                  const SourceLineRange &extent,
                                                  const std::filesystem::path &root,
                                                  ASTContext &context) {
    const auto *body = dyn_cast<CompoundStmt>(function.getBody());
    if (!body)
        return std::nullopt;
    const auto &sm = context.getSourceManager();
    auto bodyRange = sourceRange(body->getSourceRange(), sm, root);
    if (!bodyRange || bodyRange->file != extent.file || bodyRange->first < extent.first ||
        bodyRange->last > extent.last)
        return std::nullopt;

    StatementGraph graph;
    graph.opening = {extent.file, extent.first, bodyRange->first};
    graph.closing = {extent.file, bodyRange->last, extent.last};
    for (auto *stmt : body->body()) {
        auto range = sourceRange(stmt->getSourceRange(), sm, root);
        if (!range || range->file != extent.file)
            return std::nullopt;
        auto effects = summarizeMemoryEffects(*stmt, context);
        if (effects.hasJump)
            return std::nullopt;
        graph.addressesTaken.insert(effects.addressesTaken.begin(), effects.addressesTaken.end());
        mapStatementTree(stmt, graph.statements.size(), graph.owners);
        graph.statements.push_back({*range, stmt, std::move(effects)});
    }

    CFG::BuildOptions options;
    options.setAllAlwaysAdd();
    options.PruneTriviallyFalseEdges = false;
    auto cfg = CFG::buildCFG(&function, const_cast<CompoundStmt *>(body), &context, options);
    if (!cfg)
        return std::nullopt;
    graph.predecessors.resize(graph.statements.size());
    graph.controls.resize(graph.statements.size());
    connectStatements(graph, *cfg, graph.owners);
    return graph;
}

bool mayReachRead(const MemoryEffects &earlier, const MemoryEffects &use,
                  const DeclSet &addressesTaken) {
    for (const auto *written : earlier.writes) {
        if (use.reads.count(written) ||
            (use.readsUnknownMemory && addressesTaken.count(written)))
            return true;
    }
    for (const auto &store : earlier.stores) {
        if (use.readsUnknownMemory)
            return true;
        for (const auto &load : use.loads) {
            if (mayOverlap(store, load))
                return true;
        }
        // Keep the copy or initialization establishing the object containing
        // a selected field write, even if the field itself is overwritten.
        for (const auto &write : use.stores) {
            if (initializesContainer(store, write))
                return true;
        }
    }
    return false;
}

Ranges backwardSlice(const StatementGraph &graph, SliceRequest &request,
                     const CallExpr *query, ASTContext &context) {
    auto owner = graph.owners.find(query);
    std::optional<MemoryEffects> queryEffects;
    if (owner != graph.owners.end())
        queryEffects = summarizeMemoryEffects(*graph.statements[owner->second].syntax, context, query);
    auto effectsFor = [&](std::size_t id) -> const MemoryEffects & {
        if (queryEffects && owner->second == id)
            return *queryEffects;
        return graph.statements[id].effects;
    };

    StatementIDs kept;
    std::vector<std::size_t> worklist;
    std::set<const FunctionDecl *> providers;
    auto collectProviders = [&](const MemoryEffects &definition, const MemoryEffects &use) {
        for (const auto &[pointer, callee] : definition.pointerDefinitions) {
            if (use.receiverBases.count(pointer))
                providers.insert(callee);
        }
    };
    auto retain = [&](std::size_t id) {
        if (kept.insert(id).second)
            worklist.push_back(id);
    };
    for (auto line : request.anchors) {
        bool matched = line <= graph.opening.last || line >= graph.closing.first;
        for (std::size_t i = 0; i < graph.statements.size(); ++i) {
            const auto &range = graph.statements[i].range;
            if (range.first <= line && line <= range.last) {
                retain(i);
                matched = true;
            }
        }
        if (!matched)
            return {request.function};
    }
    for (std::size_t i = 0; i < worklist.size(); ++i) {
        const auto id = worklist[i];
        for (auto guard : graph.controls[id])
            retain(guard);

        // Use may-reaching definitions without kills. This keeps conflicting
        // writes as evidence and avoids assuming that two memory accesses
        // with the same field declaration refer to the same object.
        const auto &use = effectsFor(id);
        // A body can explain whether two retained accesses through a returned
        // pointer use the same receiver. Follow only direct calls supplying a
        // field base, including writes in selected receiver construction code.
        providers.insert(use.receiverCalls.begin(), use.receiverCalls.end());
        collectProviders(use, use);
        StatementIDs visited;
        std::vector<std::size_t> previous(graph.predecessors[id].begin(), graph.predecessors[id].end());
        while (!previous.empty()) {
            const auto earlier = previous.back();
            previous.pop_back();
            if (!visited.insert(earlier).second)
                continue;
            const auto &effects = effectsFor(earlier);
            collectProviders(effects, use);
            if (effects.opaqueEffect || mayReachRead(effects, use, graph.addressesTaken))
                retain(earlier);
            const auto &predecessors = graph.predecessors[earlier];
            previous.insert(previous.end(), predecessors.begin(), predecessors.end());
        }
    }

    Ranges result{graph.opening, graph.closing};
    for (auto id : kept)
        result.insert(graph.statements[id].range);
    for (const auto *callee : providers)
        request.receiverProviders.insert(declKey(callee, context.getSourceManager()));
    return result;
}

class QueryCallFinder : public RecursiveASTVisitor<QueryCallFinder> {
    const CodePosition &query;
    const SourceManager &sm;
    std::vector<const CallExpr *> matches;

public:
    QueryCallFinder(const CodePosition &query, const SourceManager &sm) : query(query), sm(sm) {}

    bool VisitCallExpr(CallExpr *call) {
        const auto source = call->getExprLoc();
        auto matchesQuery = [&](SourceLocation loc) {
            return loc.isValid() && sm.getSpellingLineNumber(loc) == query.line &&
                   sm.getSpellingColumnNumber(loc) == query.column;
        };
        if (!call->getDirectCallee() && (matchesQuery(sm.getExpansionLoc(source)) ||
                                        matchesQuery(macroArgumentSpelling(source, sm))))
            matches.push_back(call);
        return true;
    }

    const CallExpr *find(Stmt *body) {
        TraverseStmt(body);
        return matches.size() == 1 ? matches.front() : nullptr;
    }
};

std::optional<CallArgumentOmission> argumentSpan(const CallExpr &call, const ASTContext &context) {
    if (call.getNumArgs() == 0)
        return std::nullopt;
    const auto calleeEnd = call.getCallee()->getEndLoc();
    const auto close = call.getRParenLoc();
    if (calleeEnd.isInvalid() || close.isInvalid() || calleeEnd.isMacroID() || close.isMacroID())
        return std::nullopt;
    const auto &sm = context.getSourceManager();
    const auto open = Lexer::findNextToken(calleeEnd, sm, context.getLangOpts());
    if (!open || !open->is(tok::l_paren) ||
        sm.getFileID(open->getLocation()) != sm.getFileID(close) ||
        !sm.isBeforeInTranslationUnit(open->getLocation(), close))
        return std::nullopt;
    return CallArgumentOmission{
        sm.getSpellingLineNumber(open->getLocation()),
        sm.getSpellingColumnNumber(open->getLocation()) + 1,
        sm.getSpellingLineNumber(close), sm.getSpellingColumnNumber(close), call.getNumArgs()
    };
}

class SliceConsumer : public ASTConsumer {
    const std::filesystem::path &root;
    std::map<SourceLineRange, std::vector<SliceRequest *>> &requests;

public:
    SliceConsumer(const std::filesystem::path &root,
                  std::map<SourceLineRange, std::vector<SliceRequest *>> &requests)
        : root(root), requests(requests) {}

    void HandleTranslationUnit(ASTContext &context) override {
        for (const auto *decl : context.getTranslationUnitDecl()->decls()) {
            const auto *function = dyn_cast<FunctionDecl>(decl);
            if (!function || !function->doesThisDeclarationHaveABody())
                continue;
            auto range = sourceRange(function->getSourceRange(), context.getSourceManager(), root);
            if (!range)
                continue;
            auto found = requests.find(*range);
            if (found == requests.end())
                continue;
            auto graph = buildStatementGraph(*function, *range, root, context);
            if (!graph)
                continue;
            for (auto *request : found->second) {
                // Multiple views of a definition are conservatively combined.
                const auto *query = request->query
                    ? QueryCallFinder(*request->query, context.getSourceManager()).find(function->getBody())
                    : nullptr;
                request->retained.merge(backwardSlice(*graph, *request, query, context));
                if (query)
                    request->arguments = argumentSpan(*query, context);
            }
        }
    }
};

class SliceAction : public ASTFrontendAction {
    const std::filesystem::path &root;
    std::map<SourceLineRange, std::vector<SliceRequest *>> &requests;

public:
    SliceAction(const std::filesystem::path &root,
                std::map<SourceLineRange, std::vector<SliceRequest *>> &requests)
        : root(root), requests(requests) {}

    std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &, llvm::StringRef) override {
        return std::make_unique<SliceConsumer>(root, requests);
    }
};

class SliceFactory : public tooling::FrontendActionFactory {
    const std::filesystem::path &root;
    std::map<SourceLineRange, std::vector<SliceRequest *>> &requests;

public:
    SliceFactory(const std::filesystem::path &root,
                 std::map<SourceLineRange, std::vector<SliceRequest *>> &requests)
        : root(root), requests(requests) {}

    std::unique_ptr<FrontendAction> create() override {
        return std::make_unique<SliceAction>(root, requests);
    }
};

} // namespace

llvm::Error backwardSlice(const std::filesystem::path &root,
                          const clang::tooling::CompilationDatabase &commands,
                          std::vector<SliceRequest> &requests) {
    std::map<SourceLineRange, std::vector<SliceRequest *>> byFunction;
    Names translationUnits;
    for (auto &request : requests) {
        byFunction[request.function].push_back(&request);
        translationUnits.insert(request.translationUnit);
    }
    if (translationUnits.empty())
        return llvm::Error::success();
    const std::vector<std::string> files(translationUnits.begin(), translationUnits.end());
    tooling::ClangTool tool(commands, files);
    configureSourceTool(tool);
    SliceFactory factory(root, byFunction);
    if (tool.run(&factory) != 0)
        return llvm::createStringError(llvm::inconvertibleErrorCode(), "Cannot slice the source translation units");
    return llvm::Error::success();
}
} // namespace callgraph

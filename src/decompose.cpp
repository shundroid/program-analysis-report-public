#include "decompose.h"
#include "backward_slice.h"
#include "fragment_ranges.h"
#include "source_index.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>

namespace {
using namespace callgraph;
using llvm::errs;
namespace fs = std::filesystem;

struct Evidence {
    // Each declaration can contribute several independent witness or support
    // locations. A function definition line can contribute its signature alone.
    std::map<SourceLineRange, SourceLines> declarations;
    Names receiverFields;
    Names receiverProviders;
    std::optional<CodePosition> query;
};

std::set<CodePosition> collectPositions(const WitnessCallPosition &site, const fs::path &root,
                                       const CodePosition &query) {
    std::set<CodePosition> positions{query};
    for (auto point : site.positions) {
        point.file = canonicalPath(root / point.file);
        positions.insert(std::move(point));
    }
    return positions;
}

bool contains(const SourceLineRange &range, unsigned line) {
    return range.first <= line && line <= range.last;
}

const IndirectCall *findQueryCall(const Declaration &declaration, const CodePosition &site) {
    const IndirectCall *closest = nullptr;
    auto distance = [&](const IndirectCall &call) {
        return call.column < site.column ? site.column - call.column : call.column - site.column;
    };
    for (const auto &call : declaration.indirect) {
        if (call.line != site.line)
            continue;
        errs() << "    AST indirect call " << call.line << ':' << call.column
               << " (column distance " << distance(call) << ")\n";
        if (!closest || distance(call) < distance(*closest))
            closest = &call;
    }
    return closest;
}

void addSupportingEvidence(const SourceIndex &index, const Names &witnessedFunctions,
                           Names inspectCallersOf, Evidence &evidence) {
    // Type shortcuts can skip the statement selecting the receiver table.
    // Add the relevant writes and retain initializers that name witnessed targets.
    for (const auto &[range, decl] : index.declarations) {
        for (const auto &[field, lines] : decl.fieldWrites) {
            if (evidence.receiverFields.count(field)) {
                auto &anchors = evidence.declarations[range];
                anchors.insert(lines.begin(), lines.end());
                // A writer can return the configured object to its caller.
                anchors.insert(decl.returns.begin(), decl.returns.end());
                inspectCallersOf.insert(decl.key);
            }
        }
        const auto &references = decl.referenceUses;
        if (decl.global && std::any_of(witnessedFunctions.begin(), witnessedFunctions.end(),
                                      [&](const auto &key) { return references.count(key); }))
            evidence.declarations.try_emplace(range);
    }

    // Use the direct call's position, so the slice can retain the arguments
    // and their guards without quoting the rest of the caller.
    for (const auto &[range, decl] : index.declarations) {
        for (const auto &[callee, lines] : decl.calls) {
            if (inspectCallersOf.count(callee))
                evidence.declarations[range].insert(lines.begin(), lines.end());
        }
    }
}

Evidence collectEvidence(const SourceIndex &index, const WitnessCallPosition &site,
                         SourceFragment &fragment, Names &witnessedFunctions,
                         Names &queryFunctions) {
    const auto &query = fragment.site;
    const auto positions = collectPositions(site, index.root, query);
    errs() << "Query " << query.file << ':' << query.line << ':' << query.column
           << " in " << query.function << " (" << positions.size() << " witness positions)\n";
    Evidence evidence;
    for (const auto &point : positions) {
        errs() << "  witness position " << point.file << ':' << point.line
               << ':' << point.column << " in " << point.function << '\n';
        bool mapped = false;
        for (auto it = index.declarations.lower_bound({point.file, 0, 0});
             it != index.declarations.end() && it->first.file == point.file; ++it) {
            const auto &[range, decl] = *it;
            const bool hit = contains(range, point.line);
            errs() << "    indexed declaration " << decl.name << " lines " << range.first << '-'
                   << range.last << (hit ? " [contains position]\n" : "\n");
            if (!hit)
                continue;
            evidence.declarations[range].insert(point.line);
            if (decl.isFunction && decl.name == point.function)
                witnessedFunctions.insert(decl.key);
            mapped = true;
        }
        if (!mapped)
            fragment.unmapped.push_back(point);
    }

    for (const auto &[range, lines] : evidence.declarations) {
        const auto &decl = index.declarations.at(range);
        const bool match = range.file == query.file && contains(range, query.line) &&
                           decl.name == query.function;
        errs() << "  query lookup " << range.file << ':' << range.first << '-' << range.last
               << ' ' << decl.name << (match ? " [query's enclosing declaration]\n" : " [skipped]\n");
        if (!match)
            continue;
        queryFunctions.insert(decl.key);
        if (const auto *call = findQueryCall(decl, query)) {
            evidence.receiverFields = call->receiverFields;
            evidence.query = CodePosition{query.file, query.function, call->line, call->column};
            // A line-level comment cannot distinguish two calls on the same line.
            if (std::any_of(decl.indirect.begin(), decl.indirect.end(), [&](const auto &other) {
                    return other.line == call->line && other.column != call->column;
                }))
                fragment.inlineMarkerColumn = call->column;
            errs() << "  selected AST call " << call->line << ':' << call->column << '\n';
        }
    }
    for (const auto &field : evidence.receiverFields)
        errs() << "  receiver field " << field << '\n';

    return evidence;
}

} // namespace

llvm::Expected<std::vector<SourceFragment>>
decompose(const fs::path &root, const clang::tooling::CompilationDatabase &commands,
          const std::vector<WitnessCallPosition> &sites) {
    auto index = indexSource(root, commands);
    if (!index)
        return index.takeError();
    errs() << "Indexed " << index->declarations.size() << " declaration ranges for "
           << sites.size() << " call site(s)\n";

    std::vector<SourceFragment> fragments;
    std::vector<Evidence> evidence;
    for (const auto &site : sites) {
        SourceFragment fragment{site.indirectCallLocation, {}, {}};
        fragment.site.file = canonicalPath(root / fragment.site.file);
        fragment.targetsWithoutPaths = site.targetsWithoutPaths;
        fragment.truncatedTargets = site.truncatedTargets;
        Names witnessedFunctions;
        Names queryFunctions;
        auto siteEvidence = collectEvidence(*index, site, fragment, witnessedFunctions, queryFunctions);
        addSupportingEvidence(*index, witnessedFunctions, std::move(queryFunctions), siteEvidence);
        evidence.push_back(std::move(siteEvidence));
        fragments.push_back(std::move(fragment));
    }

    // Batch CFG construction across the selected sites. Each request still
    // has the evidence of just one site as its slicing criterion.
    std::vector<SliceRequest> requests;
    std::vector<std::size_t> requestSites;
    std::vector<SelectedDeclarations> selected(sites.size());
    for (std::size_t i = 0; i < sites.size(); ++i) {
        for (const auto &[range, lines] : evidence[i].declarations) {
            const auto &decl = index->declarations.at(range);
            selected[i].emplace(range, Ranges{range});
            if (decl.isFunction && !decl.shared) {
                const auto &query = evidence[i].query;
                const bool containsQuery = query && query->file == range.file &&
                                           query->function == decl.name && contains(range, query->line);
                requests.push_back({range, decl.translationUnit, lines, {},
                                    containsQuery ? query : std::nullopt, {}, {}});
                requestSites.push_back(i);
            }
        }
    }
    if (auto error = backwardSlice(root, commands, requests))
        return std::move(error);
    for (std::size_t i = 0; i < requests.size(); ++i) {
        auto &request = requests[i];
        if (!request.retained.empty())
            selected[requestSites[i]].at(request.function) = std::move(request.retained);
        if (request.arguments)
            fragments[requestSites[i]].arguments = request.arguments;
        evidence[requestSites[i]].receiverProviders.merge(request.receiverProviders);
    }
    for (std::size_t i = 0; i < sites.size(); ++i) {
        errs() << "Fragment for " << fragments[i].site.file << ':' << fragments[i].site.line << '\n';
        collectFragmentRanges(*index, std::move(selected[i]), std::move(evidence[i].receiverFields),
                              evidence[i].receiverProviders,
                              fragments[i]);
    }
    return fragments;
}

#include "fragment_ranges.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>

namespace callgraph {
namespace {

using DataDeclarations = std::multimap<std::string, SourceLineRange>;

bool visible(const SourceLines &uses, const Ranges &ranges) {
    return std::any_of(ranges.begin(), ranges.end(), [&](const auto &range) {
        const auto first = uses.lower_bound(range.first);
        return first != uses.end() && *first <= range.last;
    });
}

template <typename Visit>
void visitReferencedData(const Declaration &decl, const Ranges &retained,
                         const DataDeclarations &data, Visit visit) {
    for (const auto &[ref, lines] : decl.referenceUses) {
        if (!visible(lines, retained))
            continue;
        const auto [first, last] = data.equal_range(ref);
        for (auto target = first; target != last; ++target)
            visit(target->second);
    }
}

void collectMacros(const SourceIndex &index, const SourceLineRange &range,
                   const Ranges &retained, Ranges &output) {
    for (auto macro = index.macroDefinitions.lower_bound({range.file, range.first, 0});
         macro != index.macroDefinitions.end() && macro->first.file == range.file &&
         macro->first.first <= range.last; ++macro) {
        const auto &use = macro->first;
        if (std::any_of(retained.begin(), retained.end(), [&](const auto &lines) {
                return lines.first <= use.last && use.first <= lines.last;
            }))
            output.insert(macro->second.begin(), macro->second.end());
    }
}

Ranges projectRecord(const SourceLineRange &range, const Declaration &decl,
                     const Names &requiredFields, const Names &preserveLayout) {
    if (decl.fields.empty() || preserveLayout.count(decl.key))
        return {range};

    Ranges retained;
    for (const auto &[field, extent] : decl.fields) {
        if (requiredFields.count(field))
            retained.insert(extent);
    }
    if (retained.empty())
        return {range};
    retained.insert({range.file, range.first, range.first});
    retained.insert({range.file, range.last, range.last});
    return retained;
}

Ranges projectInitializer(const SourceLineRange &range, const NamedInitializer &initializer,
                          const Names &requiredFields, const Names &preserveLayout) {
    if (preserveLayout.count(initializer.record))
        return {range};

    Ranges retained;
    for (const auto &field : initializer.fields) {
        if (requiredFields.count(field.key))
            retained.insert(field.range);
    }
    if (retained.empty())
        return {range};
    retained.insert(initializer.opening);
    retained.insert(initializer.closing);
    return retained;
}

void mergeRanges(const Ranges &selected, SourceFragment &fragment) {
    for (const auto &range : selected) {
        auto &ranges = fragment.ranges;
        if (!ranges.empty() && ranges.back().file == range.file &&
            range.first <= ranges.back().last + 1)
            ranges.back().last = std::max(ranges.back().last, range.last);
        else
            ranges.push_back(range);
    }
    for (const auto &range : fragment.ranges) {
        fragment.lines += range.last - range.first + 1;
        fragment.marked |= range.file == fragment.site.file &&
                           range.first <= fragment.site.line && fragment.site.line <= range.last;
        llvm::errs() << "  final range " << range.file << ':' << range.first << '-' << range.last << '\n';
    }
    if (fragment.arguments) {
        const auto &arguments = *fragment.arguments;
        const bool covered = std::any_of(fragment.ranges.begin(), fragment.ranges.end(),
            [&](const auto &range) {
                return range.file == fragment.site.file && range.first <= arguments.firstLine &&
                       arguments.lastLine <= range.last;
            });
        if (covered)
            fragment.lines -= arguments.lastLine - arguments.firstLine;
        else
            fragment.arguments.reset();
    }
}

} // namespace

void collectFragmentRanges(const SourceIndex &index, SelectedDeclarations selected,
                           Names requiredFields, const Names &receiverProviders,
                           SourceFragment &fragment) {
    DataDeclarations data;
    std::map<std::string, SourceLineRange> fieldOwners;
    for (const auto &[range, decl] : index.declarations) {
        if (!decl.isFunction)
            data.emplace(decl.key, range);
        else if (receiverProviders.count(decl.key))
            // One hop from the slice. Keep the provider body for its return
            // semantics without recursively expanding its own callees.
            selected.try_emplace(range, Ranges{range});
        for (const auto &[field, extent] : decl.fields)
            fieldOwners.emplace(field, range);
    }

    std::vector<SourceLineRange> pending;
    for (const auto &[range, retained] : selected)
        pending.push_back(range);
    auto addDeclaration = [&](const SourceLineRange &range) {
        if (selected.try_emplace(range, Ranges{range}).second)
            pending.push_back(range);
    };

    for (const auto &field : requiredFields) {
        auto owner = fieldOwners.find(field);
        if (owner != fieldOwners.end())
            addDeclaration(owner->second);
    }

    // First discover the fields and layout constraints needed to project the
    // declarations. The initializers still have all of their fields here.
    const auto roots = pending;
    Names preserveLayout;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const auto range = pending[i];
        const auto &decl = index.declarations.at(range);
        const auto &retained = selected.at(range);
        visitReferencedData(decl, retained, data, addDeclaration);
        for (const auto &[field, lines] : decl.fieldUses) {
            if (visible(lines, retained))
                requiredFields.insert(field);
        }
        for (const auto &[record, lines] : decl.layoutUses) {
            if (visible(lines, retained))
                preserveLayout.insert(record);
        }
    }

    for (auto &[range, retained] : selected) {
        const auto &decl = index.declarations.at(range);
        if (!decl.fields.empty())
            retained = projectRecord(range, decl, requiredFields, preserveLayout);
        if (decl.initializer)
            retained = projectInitializer(range, *decl.initializer, requiredFields, preserveLayout);
    }

    // Walk from the original evidence again using only the lines that will be
    // printed. For example, removing .extra = &extra_value from a table also
    // removes the reference that would otherwise pull in extra_value.
    pending = roots;
    Ranges reachable(roots.begin(), roots.end());
    Ranges ranges;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const auto range = pending[i];
        const auto &decl = index.declarations.at(range);
        const auto &retained = selected.at(range);
        ranges.insert(retained.begin(), retained.end());
        visitReferencedData(decl, retained, data, [&](const SourceLineRange &target) {
            if (reachable.insert(target).second)
                pending.push_back(target);
        });
        if (decl.global || receiverProviders.count(decl.key))
            collectMacros(index, range, retained, ranges);
    }
    mergeRanges(ranges, fragment);
}
} // namespace callgraph

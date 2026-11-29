#include "decompose_command.h"
#include "decompose.h"
#include "witness_json.h"
#include "clang/Tooling/JSONCompilationDatabase.h"
#include "llvm/Support/JSON.h"

#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using namespace llvm;

std::string displayFile(const std::string &file, const fs::path &root) {
    const auto relative = fs::path(file).lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        return file;
    return relative.string();
}

void writePositionFields(json::OStream &out, const CodePosition &position,
                         const fs::path &root) {
    out.attribute("file", displayFile(position.file, root));
    out.attribute("line", position.line);
    out.attribute("column", position.column);
    out.attribute("function", position.function);
}

std::string fragmentFilename(std::size_t index) {
    return std::to_string(index) + ".c.txt";
}

void writeManifestEntry(json::OStream &out, const SourceFragment &fragment,
                        std::size_t index, const fs::path &root) {
    out.object([&] {
        out.attributeObject("site", [&] { writePositionFields(out, fragment.site, root); });
        out.attribute("file", fragmentFilename(index));
        out.attributeArray("unmapped", [&] {
            for (const auto &point : fragment.unmapped)
                out.object([&] { writePositionFields(out, point, root); });
        });
        out.attribute("targets_without_paths", fragment.targetsWithoutPaths);
        out.attribute("truncated_targets", fragment.truncatedTargets);
        out.attribute("loc", fragment.lines);
        out.attributeArray("ranges", [&] {
            for (const auto &range : fragment.ranges) {
                out.object([&] {
                    out.attribute("file", displayFile(range.file, root));
                    out.attribute("first", range.first);
                    out.attribute("last", range.last);
                });
            }
        });
        out.attribute("marked", fragment.marked);
    });
}

bool renderFragment(const SourceFragment &fragment, const fs::path &root,
                    std::ostream &text) {
    if (!text)
        return false;
    std::ifstream source;
    std::string file;
    std::string line;
    unsigned number = 0;
    for (const auto &range : fragment.ranges) {
        const bool newFile = file != range.file;
        if (newFile) {
            if (!file.empty())
                text << '\n';
            file = range.file;
            source.close();
            source.open(file);
            number = 0;
            text << "/* File: " << displayFile(file, root) << ", starting at line "
                 << range.first << " */\n";
        }

        while (number + 1 < range.first) {
            if (!std::getline(source, line))
                return false;
            ++number;
        }

        while (number < range.last) {
            if (!std::getline(source, line))
                return false;
            ++number;
            std::size_t markerWidth = 0;
            if (range.file == fragment.site.file && number == fragment.site.line) {
                const auto column = fragment.inlineMarkerColumn.value_or(0);
                if (column > 0 && column <= line.size()) {
                    // Split at the queried expression when several calls share the line.
                    const std::string marker = "/* CHECK THIS INDIRECT CALL BELOW */\n"
                        + line.substr(0, line.find_first_not_of(" \t"));
                    line.insert(column - 1, marker);
                    markerWidth = marker.size();
                } else {
                    text << "// CHECK THIS INDIRECT CALL BELOW\n";
                }
            }
            const auto &arguments = fragment.arguments;
            if (file != fragment.site.file || !arguments || number < arguments->firstLine ||
                number > arguments->lastLine) {
                text << line << '\n';
                continue;
            }
            if (number == arguments->firstLine) {
                text << line.substr(0, arguments->firstColumn - 1 + markerWidth);
                for (unsigned i = 0; i < arguments->count; ++i)
                    text << (i == 0 ? "..." : ", ...");
            }
            if (number == arguments->lastLine)
                text << line.substr(arguments->lastColumn - 1 + markerWidth) << '\n';
        }
    }
    text << '\n';
    return text.good();
}
} // namespace

int runDecompose(const char *witness, const char *root, const char *compdb,
                 const char *output) {
    auto sites = readWitnesses(witness);
    if (!sites) {
        errs() << toString(sites.takeError()) << '\n';
        return 1;
    }

    std::error_code error;
    const auto sourceRoot = fs::canonical(root, error);
    if (error) {
        errs() << "Cannot resolve source root " << root << ": " << error.message() << '\n';
        return 1;
    }
    std::string databaseError;
    auto database = clang::tooling::JSONCompilationDatabase::loadFromFile(
        compdb, databaseError, clang::tooling::JSONCommandLineSyntax::AutoDetect);
    if (!database) {
        errs() << databaseError << '\n';
        return 1;
    }
    auto fragments = decompose(sourceRoot, *database, *sites);
    if (!fragments) {
        errs() << toString(fragments.takeError()) << '\n';
        return 1;
    }

    if (!output) {
        for (const auto &fragment : *fragments) {
            if (!renderFragment(fragment, sourceRoot, std::cout)) {
                errs() << "Cannot render fragment for " << fragment.site.file << ':'
                       << fragment.site.line << '\n';
                return 1;
            }
        }
        std::cout.flush();
        if (!std::cout) {
            errs() << "Cannot write fragments to stdout\n";
            return 1;
        }
        return 0;
    }

    const fs::path destination(output);
    fs::create_directories(destination, error);
    if (error) {
        errs() << "Cannot create fragment directory " << output << ": " << error.message() << '\n';
        return 1;
    }

    for (std::size_t i = 0; i < fragments->size(); ++i) {
        auto filename = fragmentFilename(i);
        std::ofstream text(destination / filename);
        if (!renderFragment((*fragments)[i], sourceRoot, text)) {
            errs() << "Cannot render fragment " << filename << '\n';
            return 1;
        }
        text.close();
        if (!text) {
            errs() << "Cannot write fragment " << filename << '\n';
            return 1;
        }
    }

    // Stream the typed fragment metadata in the experiment runner's wire format.
    raw_fd_ostream manifest((destination / "fragments.json").string(), error);
    if (error) {
        errs() << "Cannot open fragment manifest in " << output << ": " << error.message() << '\n';
        return 1;
    }
    {
        json::OStream out(manifest, 2);
        out.array([&] {
            for (std::size_t i = 0; i < fragments->size(); ++i)
                writeManifestEntry(out, (*fragments)[i], i, sourceRoot);
        });
    }
    manifest << '\n';
    manifest.close();
    if (manifest.has_error()) {
        errs() << "Cannot write fragment manifest in " << output
               << ": " << manifest.error().message() << '\n';
        manifest.clear_error();
        return 1;
    }
    return 0;
}

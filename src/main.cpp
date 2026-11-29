#include "decompose_command.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/SourceMgr.h"

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using namespace llvm;

static int listSites(const char *moduleList) {
    std::ifstream list(moduleList);
    if (!list) {
        errs() << "Cannot open module list " << moduleList << '\n';
        return 1;
    }
    json::Array sites;
    for (std::string path; std::getline(list, path);) {
        if (path.empty())
            continue;
        LLVMContext context;
        SMDiagnostic diagnostic;
        auto module = parseIRFile(path, diagnostic, context);
        if (!module) {
            diagnostic.print("callgraph-tool", errs());
            return 1;
        }
        for (const auto &function : *module) {
            unsigned ordinal = 0;
            for (const auto &block : function) {
                for (const auto &instruction : block) {
                    const auto *call = dyn_cast<CallInst>(&instruction);
                    if (!call || !call->isIndirectCall())
                        continue;
                    json::Object site{{"module", path}, {"function", function.getName().str()},
                                      {"ordinal", ++ordinal}, {"location", nullptr}};
                    if (auto loc = call->getDebugLoc()) {
                        auto file = fs::path(loc->getFilename().str());
                        auto full = fs::path(loc->getDirectory().str()) / file;
                        site["location"] = json::Object{
                            {"file", full.lexically_normal().string()},
                            {"line", loc->getLine()}, {"column", loc->getColumn()},
                            {"kallgraph_key", file.string() + ":" + std::to_string(loc->getLine())}
                        };
                    }
                    sites.push_back(std::move(site));
                }
            }
        }
    }
    outs() << formatv("{0:2}\n", json::Value(json::Object{{"sites", std::move(sites)}}));
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && StringRef(argv[1]) == "list-sites")
        return listSites(argv[2]);
    if ((argc == 5 || argc == 6) && StringRef(argv[1]) == "decompose")
        return runDecompose(argv[2], argv[3], argv[4], argc == 6 ? argv[5] : nullptr);
    errs() << "Usage: callgraph-tool list-sites MODULE_LIST\n"
           << "       callgraph-tool decompose WITNESSES ROOT COMPILE_COMMANDS [OUTPUT]\n";
    return 2;
}

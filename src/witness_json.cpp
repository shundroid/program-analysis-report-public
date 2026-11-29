#include "witness_json.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"

#include <limits>
#include <optional>

using namespace llvm;

namespace {
std::optional<CodePosition> readPosition(const json::Object *object) {
    if (!object)
        return std::nullopt;
    const auto file = object->getString("file");
    const auto line = object->getInteger("line");
    constexpr auto max = std::numeric_limits<unsigned>::max();
    // Some nodes have a debug record with line zero. It cannot select a line.
    if (!file || file->empty() || !line || *line <= 0 || *line > max)
        return std::nullopt;
    const auto column = object->getInteger("column").getValueOr(0);
    return CodePosition{file->str(), object->getString("function").getValueOr("").str(),
                          static_cast<unsigned>(*line),
                          column >= 0 && column <= max ? static_cast<unsigned>(column) : 0};
}

Error addTargetPositions(const json::Object &target, WitnessCallPosition &site) {
    const auto *paths = target.getArray("paths");
    if (!paths)
        return createStringError(inconvertibleErrorCode(), "Witness target must contain a paths array");
    site.targetsWithoutPaths += paths->empty();
    site.truncatedTargets += target.getBoolean("truncated").getValueOr(false);

    auto addPosition = [&](const json::Object *location) {
        if (auto point = readPosition(location))
            site.positions.push_back(std::move(*point));
    };
    addPosition(target.getObject("definition"));
    for (const auto &value : *paths) {
        const auto *steps = value.getAsArray();
        if (!steps)
            return createStringError(inconvertibleErrorCode(), "Witness path must be an array");
        for (const auto &item : *steps) {
            const auto *step = item.getAsObject();
            if (!step)
                return createStringError(inconvertibleErrorCode(), "Witness step must be an object");
            for (const auto *key : {"from_location", "to_location", "location", "call_site"})
                addPosition(step->getObject(key));
        }
    }
    return Error::success();
}
} // namespace

Expected<std::vector<WitnessCallPosition>> readWitnesses(const char *path) {
    auto input = MemoryBuffer::getFile(path);
    if (!input)
        return createStringError(input.getError(), "Cannot read witnesses from %s", path);
    auto document = json::parse(input.get()->getBuffer());
    if (!document)
        return document.takeError();
    const auto *object = document->getAsObject();
    const auto *sites = object ? object->getArray("sites") : nullptr;
    if (!sites)
        return createStringError(inconvertibleErrorCode(), "Witness JSON must contain a sites array");

    std::vector<WitnessCallPosition> result;
    result.reserve(sites->size());
    for (const auto &value : *sites) {
        const auto *site = value.getAsObject();
        auto location = readPosition(site ? site->getObject("location") : nullptr);
        if (!location)
            return createStringError(inconvertibleErrorCode(), "Witness site has no source position");
        WitnessCallPosition witness{std::move(*location), {}};
        const auto *targets = site->getArray("targets");
        if (!targets)
            return createStringError(inconvertibleErrorCode(), "Witness site must contain a targets array");
        for (const auto &item : *targets) {
            const auto *target = item.getAsObject();
            if (!target)
                return createStringError(inconvertibleErrorCode(), "Witness target must be an object");
            if (auto error = addTargetPositions(*target, witness))
                return std::move(error);
        }
        result.push_back(std::move(witness));
    }
    return result;
}

#pragma once
#include "lixteen/library/parts_database.h"
#include "lixteen/fab/fab_exporter.h"

namespace lixteen::library
{
// The instance owns the revision through its qualified footprint ID. Project
// copies stay available for undo and offline use even after a catalogue update.
struct LockedDevice
{
    std::string key, part, symbol, footprint, manufacturer, mpn, sku, specs, datasheet;
    std::string assembly, interfaceId, sourceDigest, revision;
    int pins = 0;
    bool released = false;
    std::string symbolId() const { return key + ":" + symbol; }
    std::string footprintId() const { return key + ":" + footprint; }
    std::string directory() const { return ".vialeap/bindings/" + key; }
};

struct ProjectRevisionSource
{
    PartRecord part;
    std::string symbol, footprint, symbolText, footprintText, model, companion, extension;
    std::string digest, revision, interfaceId, pads;
    int pins = 0;
    bool released = false;
};

struct ProjectUse
{
    std::string uuid, ref, partId, symbol, footprint, value, mpn, manufacturer, sku;
    bool dnp = false;
};

struct ReplacementImpact
{
    ProjectUse before;
    LockedDevice target;
    std::string channel;
    bool assemblyChanged = false;
    bool channelOnly = false;
    std::string change;
};

class ProjectBinding
{
public:
    static bool managed(std::string_view id);
    static LockedDevice Place(PartsDatabase& db, const std::filesystem::path& root, const std::string& id);
    static LockedDevice Read(const std::filesystem::path& root, const std::string& footprint);
    static bool Withdrawn(const PartsDatabase& db, const LockedDevice& item);
    static std::vector<ReplacementImpact> Plan(const std::filesystem::path& root,
        const std::vector<ProjectUse>& selected, const LockedDevice& target,
        const std::string& channel, const PartsDatabase* db);
    static void ResolveBom(const std::filesystem::path& root, std::vector<fab::FabComponentInput>& rows,
                           const PartsDatabase* db);
private:
    friend struct ProjectBindingTestAccess;
    static ProjectRevisionSource capture(PartsDatabase&, const std::string&, bool trial);
    static LockedDevice publish(const std::filesystem::path&, ProjectRevisionSource);
    static void prepare(ProjectRevisionSource&);
    static std::string padChanges(const std::string&, const std::string&);
    static std::vector<ReplacementImpact> plan(const std::filesystem::path&, const std::vector<ProjectUse>&,
        const LockedDevice&, const std::string&, const PartsDatabase*, bool trial);
    static void resolve(const std::filesystem::path&, std::vector<fab::FabComponentInput>&,
                        const PartsDatabase*, bool trial);
};
}

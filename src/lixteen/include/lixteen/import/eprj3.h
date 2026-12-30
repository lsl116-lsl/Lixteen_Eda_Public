#pragma once

#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace lixteen::import
{
// Folder projects describe separate object streams. Inspect only the manifest
// during discovery. Materialize the selected streams once, before native import.
struct ProFolderResult
{
    bool schematic = false;
    bool pcb = false;
    std::string error;
    std::vector<std::string> warnings;
};

ProFolderResult InspectProFolder(const std::filesystem::path& manifest);
ProFolderResult ConvertProFolder(const std::filesystem::path& manifest,
                                 const std::filesystem::path& archive,
                                 bool schematic, bool pcb, std::stop_token stop = {});
}

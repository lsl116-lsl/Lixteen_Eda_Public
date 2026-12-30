#pragma once
#include <filesystem>
#include <string>

namespace lixteen::library
{
std::string DecodeEmbeddedModel(const std::string& encoded, const std::string& checksum);
struct ProjectModelRef
{
    std::filesystem::path file;
    std::string diagnostic;
};
ProjectModelRef ResolveProjectModel(const std::filesystem::path& root,
                                    const std::filesystem::path& owner,
                                    const std::string& footprint);
std::string RetargetProjectModel(const std::string& footprint, const std::string& uri);
}

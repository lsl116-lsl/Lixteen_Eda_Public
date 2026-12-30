#pragma once

#include <array>
#include <filesystem>
#include <fstream>
#include <string>

namespace lixteen::workbench
{
// Shared by the Windows launcher and the workbench when started directly.
// The calling process checks KICAD_CACHE_HOME first. Only the default changes.
inline std::filesystem::path UserCacheHome(const std::filesystem::path& configHome,
                                           const std::filesystem::path& localAppData)
{
    const auto fallback = localAppData / "LixteenEDA" / "cache";
    if (configHome.empty()) return fallback;
    try
    {
        std::ifstream input(configHome / "10.0" / "lixteen_cache_root.txt",std::ios::binary);
        if (!input) return fallback;
        std::array<char,16384> buf{};
        input.read(buf.data(),buf.size());
        if (!input.eof()) return fallback;
        std::string raw(buf.data(),static_cast<std::size_t>(input.gcount()));
        if (raw.compare(0,3,"\xEF\xBB\xBF")==0) raw.erase(0,3);
        while (!raw.empty() && (raw.back()=='\n' || raw.back()=='\r')) raw.pop_back();
        if (raw.empty() || raw.find_first_of("\r\n")!=std::string::npos ||
            raw.find('\0')!=std::string::npos) return fallback;
#ifdef _WIN32
        if (raw.size()<=3 || raw[1]!=':' || (raw[2]!='\\' && raw[2]!='/') ||
            raw.find_first_of(":*?\"<>|",2)!=std::string::npos) return fallback;
#endif
        const auto path=std::filesystem::u8path(raw).lexically_normal();
        return path.is_absolute() && path!=path.root_path() ? path : fallback;
    }
    catch (...) { return fallback; }
}
}

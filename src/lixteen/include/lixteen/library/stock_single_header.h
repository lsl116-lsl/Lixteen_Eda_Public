#pragma once

#include "lixteen/contracts/library_contract.h"

#include <string>
#include <vector>

namespace lixteen::library::stock
{
// One vertical 2.54 mm family shared by the symbol/footprint pickers, catalog and disk seed.
// Keep the historical template ID distinct from the canonical on-disk FPID.
struct SingleHeader
{
    int pins;
    std::string symbol;
    std::string templateId;
    std::string stem;
    std::string fpid;
    std::string Vrml() const;
    static constexpr double pitch = 2.54;
    static constexpr double drill = 1.0;
    static constexpr double land = 1.7;
};

inline const std::vector<SingleHeader>& SingleHeaders()
{
    static const auto rows = [] {
        std::vector<SingleHeader> result;
        for (int n = 2; n <= 16; ++n)
        {
            const auto count = (n < 10 ? "0" : "") + std::to_string(n);
            const auto stem = "HDR_1x" + count + "_P2.54_V";
            result.push_back({n, "Conn_01x" + count, "PinHeader_1x" + count + "_P2.54mm_Vertical",
                              stem, std::string(contracts::kFpLibConn) + ":" + stem});
        }
        return result;
    }();
    return rows;
}
} // namespace lixteen::library::stock

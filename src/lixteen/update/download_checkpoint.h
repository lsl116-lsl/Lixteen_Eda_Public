#pragma once

#include "download_plan.h"

#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

namespace lixteen::update::transfer
{
// The length of a sparse/preallocated file is never a checkpoint. Each marker
// follows its data write. These are hints only: the final digest is mandatory.
class Checkpoint
{
public:
    Checkpoint(const std::filesystem::path& path, std::uint64_t size, const std::string& hash) :
        part(path), index(path.wstring() + L".resume"), length(size),
        header("VL1:" + hash + ":" + std::to_string(size) + "\n"),
        blocks((size + Block - 1) / Block, '0')
    {}

    bool open(bool reset)
    {
        std::error_code ec;
        if (!reset && std::filesystem::file_size(part, ec) == length &&
            std::filesystem::file_size(index, ec) == header.size() + blocks.size())
        {
            std::ifstream file(index, std::ios::binary);
            std::string saved(header.size(), '\0');
            if (file.read(saved.data(), saved.size()) && saved == header &&
                file.read(blocks.data(), blocks.size()) &&
                blocks.find_first_not_of("0DL") == std::string::npos)
                return connect();
        }
        return restart();
    }

    bool restart()
    {
        close();
        std::fill(blocks.begin(), blocks.end(), '0');
        // Invalidate the old map before replacing its data.
        std::ofstream map(index, std::ios::binary | std::ios::trunc);
        if (!map) return false;
        std::ofstream data(part, std::ios::binary | std::ios::trunc);
        if (!data) return false;
        data.close();
        std::error_code ec;
        std::filesystem::resize_file(part, length, ec);
        if (ec) return false;
        map << header << blocks;
        map.close();
        return map.good() && connect();
    }

    void close()
    {
        if (payload.is_open()) payload.close();
        if (markers.is_open()) markers.close();
    }

    void discard()
    {
        close();
        std::error_code ec;
        std::filesystem::remove(index, ec);
        std::filesystem::remove(part, ec);
    }

    std::uint64_t bytes(std::size_t block) const
    {
        return std::min(Block, length - block * Block);
    }

    // Caller serializes all writes. A worker owns a disjoint set of blocks.
    bool put(std::size_t block, const char* buf, char flag)
    {
        if (block >= blocks.size() || blocks[block] != '0') return false;
        payload.seekp(block * Block);
        if (!payload.write(buf, bytes(block)).flush()) return false;
        markers.seekp(header.size() + block);
        if (!markers.put(flag).flush()) return false;
        blocks[block] = flag;
        return true;
    }

    std::uint64_t count(char flag) const
    {
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < blocks.size(); ++i)
            if (blocks[i] == flag) sum += bytes(i);
        return sum;
    }

    // Copy from a previously verified installer; no paths come from the network.
    bool seed(const std::filesystem::path& base, const Delta& delta,
              const std::function<bool()>& stop)
    {
        std::ifstream source(base, std::ios::binary);
        std::vector<char> buf(Block);
        for (const auto& span : delta.spans)
        {
            for (std::uint64_t i = 0; i < span.blocks; ++i)
            {
                if (stop()) return false;
                if (blocks[span.first + i] != '0') continue;
                source.seekg(span.source + i * Block);
                if (!source.read(buf.data(), Block) || !put(span.first + i, buf.data(), 'L'))
                    return false;
            }
        }
        return true;
    }

    const std::filesystem::path part, index;
    const std::uint64_t length;
    const std::string header;
    std::string blocks;

private:
    bool connect()
    {
        const auto mode = std::ios::binary | std::ios::in | std::ios::out;
        payload.open(part, mode);
        markers.open(index, mode);
        return payload.good() && markers.good();
    }
    std::fstream payload, markers;
};
} // namespace lixteen::update::transfer

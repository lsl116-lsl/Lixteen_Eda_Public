#include "project_model_reference.h"
#include "lixteen/cloud/cloud_sync.h"

#include <cstring>
#include <stdexcept>
#include <vector>

#ifdef LIXTEEN_EMBEDDED_MODEL
#include <mmh3_hash.h>
#include <zstd.h>
#endif

namespace lixteen::library
{
std::string DecodeEmbeddedModel(const std::string& encoded, const std::string& checksum)
{
#ifdef LIXTEEN_EMBEDDED_MODEL
    // Mirror KiCad EMBEDDED_FILES::DecompressAndDecode without a wx dependency.
    // Bound the allocation before opening the compressed stream.
    std::vector<uint8_t> compressed;
    if (encoded.empty() || encoded.size()>48u*1024u*1024u ||
        !cloud::Base64Decode(encoded,compressed) || compressed.empty())
        throw std::runtime_error("内嵌模型编码错误或过大");
    const auto size=ZSTD_getFrameContentSize(compressed.data(),compressed.size());
    if (!size || size>64u*1024u*1024u ||
        ZSTD_findFrameCompressedSize(compressed.data(),compressed.size())!=compressed.size())
        throw std::runtime_error("内嵌模型压缩帧损坏或超过 64 MB");
    std::string bytes(static_cast<size_t>(size),'\0');
    if (ZSTD_decompress(bytes.data(),bytes.size(),compressed.data(),compressed.size())!=size)
        throw std::runtime_error("无法解压内嵌模型");

    bool match=false;
    if (checksum.size()==32)
    {
        MMH3_HASH hash(0xABBA2345); // EMBEDDED_FILES::Seed()
        hash.add(bytes);
        match=hash.digest().ToString()==checksum;
    }
    else if (checksum.size()==64)
        match=cloud::ComputeSha256Hex(bytes)==checksum;
    if (!match) throw std::runtime_error("内嵌模型校验失败");
    return bytes;
#else
    (void)encoded;
    (void)checksum;
    throw std::runtime_error("当前构建缺少 Zstandard，无法读取内嵌模型");
#endif
}
}

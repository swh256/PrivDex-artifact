#include "privdex/snapshot/tree_sidecar.h"

#include <cstring>
#include <filesystem>
#include <limits>

namespace privdex
{

namespace
{

constexpr char kMagic[4] = {'P', 'D', 'X', 'T'};
constexpr uint32_t kVersion = 1;
constexpr uint32_t kDtypeI32 = 4;
constexpr size_t kHeaderBytes = 12;

} // namespace

bool TreeSidecarWriter::open(const std::string& path, std::string& error_out)
{
    path_ = path;
    std::error_code ec;
    const auto dir = std::filesystem::path(path).parent_path();
    if (!dir.empty())
    {
        std::filesystem::create_directories(dir, ec);
    }
    out_.open(path, std::ios::binary | std::ios::trunc);
    if (!out_)
    {
        error_out = "tree sidecar: cannot open '" + path + "' for writing";
        return false;
    }
    out_.write(kMagic, 4);
    const uint32_t version = kVersion;
    const uint32_t dtype = kDtypeI32;
    out_.write(reinterpret_cast<const char*>(&version), sizeof(version));
    out_.write(reinterpret_cast<const char*>(&dtype), sizeof(dtype));
    if (!out_)
    {
        error_out = "tree sidecar: header write failed for '" + path + "'";
        return false;
    }
    return true;
}

bool TreeSidecarWriter::append_leaf(const int64_t* lower,
                                    const int64_t* upper,
                                    int64_t tree_len,
                                    std::string& error_out)
{
    std::vector<int32_t> buf(static_cast<size_t>(tree_len));
    auto convert_and_write = [&](const int64_t* src) -> bool
    {
        for (int64_t v = 0; v < tree_len; ++v)
        {
            const int64_t x = src[v];
            if (x < std::numeric_limits<int32_t>::min()
                || x > std::numeric_limits<int32_t>::max())
            {
                error_out = "tree sidecar: count " + std::to_string(x)
                            + " does not fit int32 (table beyond 2^31 rows?)";
                return false;
            }
            buf[static_cast<size_t>(v)] = static_cast<int32_t>(x);
        }
        out_.write(reinterpret_cast<const char*>(buf.data()),
                   static_cast<std::streamsize>(buf.size() * sizeof(int32_t)));
        return static_cast<bool>(out_);
    };
    if (!convert_and_write(lower) || !convert_and_write(upper))
    {
        if (error_out.empty())
        {
            error_out = "tree sidecar: write failed for '" + path_ + "'";
        }
        return false;
    }
    return true;
}

bool TreeSidecarWriter::close(std::string& error_out)
{
    out_.close();
    if (out_.fail())
    {
        error_out = "tree sidecar: close failed for '" + path_ + "'";
        return false;
    }
    return true;
}

bool load_tree_sidecar(const std::string& path,
                       int64_t num_leaves,
                       int64_t tree_len,
                       std::vector<int64_t>& lower_out,
                       std::vector<int64_t>& upper_out,
                       std::string& error_out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        error_out = "tree sidecar: cannot open '" + path + "'";
        return false;
    }

    char magic[4] = {};
    uint32_t version = 0;
    uint32_t dtype = 0;
    in.read(magic, 4);
    in.read(reinterpret_cast<char*>(&version), sizeof(version));
    in.read(reinterpret_cast<char*>(&dtype), sizeof(dtype));
    if (!in || std::memcmp(magic, kMagic, 4) != 0)
    {
        error_out = "tree sidecar: '" + path + "' has no PDXT header";
        return false;
    }
    if (version != kVersion)
    {
        error_out = "tree sidecar: '" + path + "' has unsupported version "
                    + std::to_string(version);
        return false;
    }
    if (dtype != kDtypeI32)
    {
        error_out = "tree sidecar: '" + path + "' has unsupported dtype "
                    + std::to_string(dtype);
        return false;
    }

    if (num_leaves < 0 || tree_len <= 0)
    {
        error_out = "tree sidecar: invalid descriptor geometry";
        return false;
    }
    const uint64_t nodes = static_cast<uint64_t>(num_leaves)
                         * static_cast<uint64_t>(tree_len);
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec)
    {
        error_out = "tree sidecar: cannot stat '" + path + "': " + ec.message();
        return false;
    }
    const uint64_t expected = kHeaderBytes + 2 * nodes * sizeof(int32_t);
    if (size != expected)
    {
        error_out = "tree sidecar: '" + path + "' has size "
                    + std::to_string(size) + ", expected "
                    + std::to_string(expected) + " (num_leaves "
                    + std::to_string(num_leaves) + " * tree_len "
                    + std::to_string(tree_len) + ")";
        return false;
    }

    lower_out.assign(static_cast<size_t>(nodes), 0);
    upper_out.assign(static_cast<size_t>(nodes), 0);
    std::vector<int32_t> buf(static_cast<size_t>(tree_len));
    auto read_block = [&](std::vector<int64_t>& dst, int64_t leaf) -> bool
    {
        in.read(reinterpret_cast<char*>(buf.data()),
                static_cast<std::streamsize>(buf.size() * sizeof(int32_t)));
        if (!in) return false;
        const size_t base = static_cast<size_t>(leaf)
                          * static_cast<size_t>(tree_len);
        for (int64_t v = 0; v < tree_len; ++v)
        {
            dst[base + static_cast<size_t>(v)] = buf[static_cast<size_t>(v)];
        }
        return true;
    };
    for (int64_t leaf = 0; leaf < num_leaves; ++leaf)
    {
        if (!read_block(lower_out, leaf) || !read_block(upper_out, leaf))
        {
            error_out = "tree sidecar: short read in '" + path + "' at leaf "
                        + std::to_string(leaf);
            return false;
        }
    }
    return true;
}

} // namespace privdex

#include "privdex/dp/rng.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/rand.h>

namespace privdex::dp
{

namespace
{

std::atomic<bool> g_insecure_seeded{false};

/// Per-thread buffer of not-yet-returned CSPRNG words. Refilled in one
/// RAND_bytes call (one call per word costs a provider lookup each time, see
/// src/mpc/backend.cpp); wiped on thread exit because unread words are future
/// noise and share masks.
struct CsprngBuffer
{
    std::array<uint64_t, 1024> words{};
    size_t next = 1024;

    CsprngBuffer() = default;
    CsprngBuffer(const CsprngBuffer&) = delete;
    CsprngBuffer& operator=(const CsprngBuffer&) = delete;
    ~CsprngBuffer() { OPENSSL_cleanse(words.data(), sizeof(words)); }
};

} // anonymous namespace

void enable_insecure_seeded_rng()
{
    g_insecure_seeded.store(true, std::memory_order_relaxed);
}

bool insecure_seeded_rng()
{
    return g_insecure_seeded.load(std::memory_order_relaxed);
}

CsprngBits::result_type CsprngBits::operator()()
{
    thread_local CsprngBuffer buf;
    if (buf.next == buf.words.size())
    {
        if (RAND_bytes(reinterpret_cast<unsigned char*>(buf.words.data()),
                       static_cast<int>(sizeof(buf.words)))
            != 1)
        {
            throw std::runtime_error(
                "privdex::dp::CsprngBits: OpenSSL RAND_bytes failed; refusing to "
                "draw DP noise or share masks without secure randomness");
        }
        buf.next = 0;
    }
    const uint64_t word = buf.words[buf.next];
    buf.words[buf.next] = 0;
    ++buf.next;
    return word;
}

ShareRng::ShareRng(uint64_t seed)
    : seeded_(insecure_seeded_rng()), engine_(seed)
{
}

} // namespace privdex::dp

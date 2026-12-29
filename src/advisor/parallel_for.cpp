#include "privdex/advisor/parallel_for.h"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace privdex::advisor
{

namespace
{
std::atomic_int g_advisor_threads{0};
} // namespace

int advisor_threads()
{
    const int configured = g_advisor_threads.load();
    if (configured > 0) return configured;
    const unsigned hw = std::thread::hardware_concurrency();
    return static_cast<int>(std::min<unsigned>(hw == 0 ? 1 : hw, 32));
}

void set_advisor_threads(int n)
{
    g_advisor_threads.store(std::max(n, 0));
}

void parallel_for(size_t n, const std::function<void(size_t)>& fn)
{
    if (n == 0) return;
    const auto workers =
        std::min<size_t>(static_cast<size_t>(advisor_threads()), n);

    std::atomic_size_t next{0};
    std::exception_ptr first_error;
    std::mutex error_mu;

    auto body = [&]()
    {
        for (;;)
        {
            const size_t i = next.fetch_add(1);
            if (i >= n) return;
            try
            {
                fn(i);
            }
            catch (...)
            {
                {
                    std::lock_guard<std::mutex> lock(error_mu);
                    if (!first_error)
                    {
                        first_error = std::current_exception();
                    }
                }
                next.store(n); // stop claiming further items
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t t = 0; t < workers; ++t)
    {
        threads.emplace_back(body);
    }
    for (auto& t : threads)
    {
        t.join();
    }
    if (first_error)
    {
        std::rethrow_exception(first_error);
    }
}

} // namespace privdex::advisor

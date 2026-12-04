#include "job_system.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

namespace nane {
namespace {
struct Batch {
    const std::function<void(std::size_t)>& job;
    std::size_t count;
    std::atomic<std::size_t> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr failure{};

    void drain() noexcept {
        try {
            while (!failed.load(std::memory_order_relaxed)) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= count)
                    break;
                job(index);
            }
        } catch (...) {
            // Only the winner writes. The owner reads after joining the batch.
            if (!failed.exchange(true, std::memory_order_relaxed))
                failure = std::current_exception();
        }
    }
};

#if defined(_WIN32)
void CALLBACK run_batch(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
    static_cast<Batch*>(context)->drain();
}
#endif
} // namespace

void parallel_for_jobs(const std::size_t count, const std::function<void(std::size_t)>& job,
                       const std::size_t concurrency_limit) {
    const unsigned cores = std::thread::hardware_concurrency();
    const auto lanes = std::min({count, concurrency_limit, std::size_t(cores > 1 ? cores - 1 : 1)});
    if (lanes <= 1) {
        for (std::size_t index = 0; index < count; ++index)
            job(index);
        return;
    }
    Batch batch{job, count};
#if defined(_WIN32)
    const std::unique_ptr<TP_WORK, decltype(&CloseThreadpoolWork)> work(
        CreateThreadpoolWork(run_batch, &batch, nullptr), CloseThreadpoolWork);
    if (work) {
        for (std::size_t lane = 1; lane < lanes; ++lane)
            SubmitThreadpoolWork(work.get());
    }
    batch.drain();
    if (work)
        WaitForThreadpoolWorkCallbacks(work.get(), TRUE);
#else
    // POSIX has no process thread pool. Callers are cold batches (asset
    // preparation and shipping), so per-call lanes cost far less than the work.
    // The jthreads join before `batch` leaves scope.
    {
        std::vector<std::jthread> helpers;
        helpers.reserve(lanes - 1);
        try {
            for (std::size_t lane = 1; lane < lanes; ++lane)
                helpers.emplace_back([&batch] { batch.drain(); });
        } catch (const std::system_error&) {
            // Thread exhaustion degrades to fewer lanes; the caller still drains.
        }
        batch.drain();
    }
#endif
    if (batch.failure)
        std::rethrow_exception(batch.failure);
}
} // namespace nane

#pragma once

/**
 * @file
 * @brief persistent worker threads that run one job at a time on all threads
 */

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

namespace openrast {

/**
 * @brief fixed set of worker threads that run one job at a time on all threads together
 * @note workers spin for a moment after a job before they go to sleep, a frame starts
 *       several jobs right after each other and waking a sleeping thread costs tens of microseconds
 */
class thread_pool_t {
public:
    /**
     * @param thread_count threads including the one calling run(), 0 = one per physical core
     */
    explicit thread_pool_t(unsigned thread_count);
    ~thread_pool_t();

    thread_pool_t(const thread_pool_t &) = delete;
    thread_pool_t &operator=(const thread_pool_t &) = delete;

    unsigned size() const { return thread_count_; }

    /**
     * @brief calls job(thread_index) once on every thread, the caller is thread 0. returns when all calls returned
     * @note not reentrant, job must not call run() itself
     */
    template <typename Job>
    void run(Job &&job) {
        if (thread_count_ == 1) {
            job(0u);
            return;
        }
        using job_type = std::remove_reference_t<Job>;
        run_erased([](void *context, const unsigned thread) { (*static_cast<job_type *>(context))(thread); }, &job);
    }

    /**
     * @brief calls body(item, thread_index) for every item in [0, count), threads take the next free item
     *        when they are done with one, so items may take very different time. a single item runs on the
     *        calling thread (thread_index 0) without waking the others
     */
    template <typename Body>
    void parallel_for(const size_t count, Body &&body) {
        if (count == 0) return;
        if (count == 1) {
            // waking the workers would take longer than most single items
            body(size_t{0}, 0u);
            return;
        }
        std::atomic<size_t> next{0};
        run([&](const unsigned thread) {
            for (size_t item = next.fetch_add(1, std::memory_order_relaxed); item < count;
                 item = next.fetch_add(1, std::memory_order_relaxed)) {
                body(item, thread);
            }
        });
    }

    /**
     * @return number of hardware threads, at least 1
     */
    static unsigned hardware_threads();

    /**
     * @return cpu cores without counting SMT siblings twice, hardware_threads() where that can't be found out
     * @note the second thread of a core barely helps rasterizing, it makes small frames slower because
     *       every phase waits for the slowest thread
     */
    static unsigned physical_cores();

private:
    using job_fn_t = void (*)(void *, unsigned);

    void run_erased(job_fn_t fn, void *context);
    void worker_loop(unsigned index);

    unsigned thread_count_;
    std::vector<std::thread> workers_;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;

    // a new job bumps the generation, every worker runs each generation once
    std::atomic<uint64_t> generation_{0};
    std::atomic<unsigned> pending_{0};
    bool stopping_ = false;

    job_fn_t job_fn_ = nullptr;
    void *job_context_ = nullptr;
};

} // namespace openrast

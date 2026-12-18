/**
 * @file
 * @brief worker threads that spin for a moment between jobs before they sleep
 */

#include "thread_pool.hpp"
#include <immintrin.h>
#include <cstdio>
#include <set>
#include <string>

namespace openrast {

namespace {

// about 50 to 100 microseconds of spinning on current cpus before a thread gives up and sleeps
constexpr int SPIN_ITERATIONS = 1 << 12;

} // namespace

unsigned thread_pool_t::hardware_threads() {
    const unsigned count = std::thread::hardware_concurrency();
    return count == 0 ? 1 : count;
}

unsigned thread_pool_t::physical_cores() {
    const unsigned threads = hardware_threads();
    // linux: every cpu lists the cpus sharing its core, count the distinct lists
    std::set<std::string> cores;
    for (unsigned cpu = 0; cpu < threads; ++cpu) {
        char path[96];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", cpu);
        FILE *file = fopen(path, "r");
        if (!file) continue; // offline cpu, or not linux
        char siblings[256] = {};
        const bool ok = fgets(siblings, sizeof(siblings), file) != nullptr;
        fclose(file);
        if (ok) cores.insert(siblings);
    }
    return cores.empty() ? threads : static_cast<unsigned>(cores.size());
}

thread_pool_t::thread_pool_t(const unsigned thread_count)
    : thread_count_(thread_count == 0 ? physical_cores() : thread_count) {
    workers_.reserve(thread_count_ - 1);
    for (unsigned i = 1; i < thread_count_; ++i) workers_.emplace_back([this, i] { worker_loop(i); });
}

thread_pool_t::~thread_pool_t() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    for (std::thread &worker : workers_) worker.join();
}

void thread_pool_t::run_erased(const job_fn_t fn, void *context) {
    job_fn_ = fn;
    job_context_ = context;
    pending_.store(thread_count_ - 1, std::memory_order_relaxed);
    {
        // under the lock, so a worker about to sleep either sees the new generation or gets the notify
        std::lock_guard<std::mutex> lock(mutex_);
        generation_.fetch_add(1, std::memory_order_release);
    }
    wake_.notify_all();

    fn(context, 0);

    for (int i = 0; i < SPIN_ITERATIONS; ++i) {
        if (pending_.load(std::memory_order_acquire) == 0) return;
        _mm_pause();
    }
    std::unique_lock<std::mutex> lock(mutex_);
    done_.wait(lock, [this] { return pending_.load(std::memory_order_acquire) == 0; });
}

void thread_pool_t::worker_loop(const unsigned index) {
    uint64_t seen = 0;

    for (;;) {
        uint64_t current = generation_.load(std::memory_order_acquire);
        for (int i = 0; i < SPIN_ITERATIONS && current == seen; ++i) {
            _mm_pause();
            current = generation_.load(std::memory_order_acquire);
        }

        if (current == seen) {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || generation_.load(std::memory_order_acquire) != seen; });
            if (stopping_) return;
            current = generation_.load(std::memory_order_acquire);
        }

        seen = current;
        job_fn_(job_context_, index);

        if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            // the lock makes sure the caller is either still spinning or already waiting on done_
            std::lock_guard<std::mutex> lock(mutex_);
            done_.notify_one();
        }
    }
}

} // namespace openrast

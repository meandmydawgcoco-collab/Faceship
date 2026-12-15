// raster_pool.cpp - helper threads for the software renderer.
//
// A big triangle is cut into bands of rows; the helpers and the game's own
// thread each take bands until none are left. G2_RENDER_THREADS=<n> sets the
// number of helpers (default: one per CPU core, minus one; 0 turns them off).
#include "raster_pool.h"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct Pool {
    std::vector<std::thread> threads;
    std::mutex m;
    std::condition_variable cv;
    const std::function<void(int)>* fn = nullptr;
    std::atomic<int> next{0}, done{0};
    int total = 0;
    uint64_t gen = 0;
    bool started = false;
    int size = 0;

    void work() {
        int j;
        while ((j = next.fetch_add(1)) < total) { (*fn)(j); done.fetch_add(1); }
    }
    void loop() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m);
                cv.wait(lk, [&] { return gen != seen; });
                seen = gen;
            }
            work();
        }
    }
    void start() {
        started = true;
        unsigned hw = std::thread::hardware_concurrency();
        int n = hw > 1 ? (int)hw - 1 : 0;
        if (n > 15) n = 15;
        if (const char* e = std::getenv("G2_RENDER_THREADS")) n = std::atoi(e);
        if (n < 0) n = 0;
        size = n;
        for (int i = 0; i < n; i++) threads.emplace_back([this] { loop(); });
        for (auto& t : threads) t.detach();
        std::fprintf(stderr, "[gx] software renderer uses %d helper threads\n", n);
    }
};
Pool g_pool;
}

int raster_pool_size() {
    if (!g_pool.started) g_pool.start();
    return g_pool.size;
}

void raster_parallel(int jobs, const std::function<void(int)>& fn) {
    if (!g_pool.started) g_pool.start();
    if (g_pool.size == 0 || jobs <= 1) { for (int i = 0; i < jobs; i++) fn(i); return; }
    {
        std::lock_guard<std::mutex> lk(g_pool.m);
        g_pool.fn = &fn;
        g_pool.total = jobs;
        g_pool.done.store(0);
        g_pool.next.store(0);
        g_pool.gen++;
    }
    g_pool.cv.notify_all();
    g_pool.work();
    while (g_pool.done.load() < jobs) std::this_thread::yield();
}

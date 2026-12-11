#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory_resource>
#include <random>
#include <vector>

#include <benchmark/benchmark.h>

#include "bumpalloc.h"
#include "std_allocator.h"

namespace {
    constexpr std::size_t g_buffer_size = 64 * 1024 + bump::chunk::header_size;
    constexpr std::size_t g_ops_per_cycle = 1024;

    struct aligned_buffer {
        alignas(bump::bump_allocator::chunk_alignment) std::array<std::byte, g_buffer_size> bytes{};
    };

    void bm_bump_adopted_small(benchmark::State& state) {
        const auto alloc_size = static_cast<std::size_t>(state.range(0));
        aligned_buffer buf;
        bump::bump_allocator alloc{g_buffer_size, bump::flags::NONE};
        if (const auto ok = alloc.adopt(buf.bytes.data(), buf.bytes.size(), bump::flags::KEEP); !ok) {
            state.SkipWithError("adopt failed");
            return;
        }

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                auto p = alloc.allocate(alloc_size, 8);
                benchmark::DoNotOptimize(p);
            }
            state.PauseTiming();
            alloc.reset();
            state.ResumeTiming();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
        state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle * alloc_size));
    }

    void bm_bump_local_small(benchmark::State& state) {
        const auto alloc_size = static_cast<std::size_t>(state.range(0));
        aligned_buffer buf;
        bump::bump_allocator alloc{g_buffer_size, bump::flags::NONE};
        if (const auto ok = alloc.adopt(buf.bytes.data(), buf.bytes.size(), bump::flags::KEEP); !ok) {
            state.SkipWithError("adopt failed");
            return;
        }

        alignas(bump::bump_allocator::local_allocator) std::byte storage[sizeof(bump::bump_allocator::local_allocator)];
        auto* local = new (storage) bump::bump_allocator::local_allocator{alloc.make_local(4096)};

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                auto p = local->allocate(alloc_size, 8);
                benchmark::DoNotOptimize(p);
            }
            state.PauseTiming();
            local->~local_allocator();
            alloc.reset();
            local = new (storage) bump::bump_allocator::local_allocator{alloc.make_local(4096)};
            state.ResumeTiming();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
        state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle * alloc_size));
    }

    void bm_pmr_buffer_small(benchmark::State& state) {
        const auto alloc_size = static_cast<std::size_t>(state.range(0));
        aligned_buffer buf;
        std::pmr::monotonic_buffer_resource mbr{
            buf.bytes.data(), buf.bytes.size(), std::pmr::null_memory_resource()
        };

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                void* p = mbr.allocate(alloc_size, 8);
                benchmark::DoNotOptimize(p);
            }
            state.PauseTiming();
            mbr.release();
            state.ResumeTiming();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
        state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle * alloc_size));
    }

    void bm_bump_cycle_fast(benchmark::State& state) {
        aligned_buffer buf;
        bump::bump_allocator alloc{g_buffer_size, bump::flags::NONE};
        (void)alloc.adopt(buf.bytes.data(), buf.bytes.size(), bump::flags::KEEP);

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                auto p = alloc.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
    }

    void bm_bump_cycle_local(benchmark::State& state) {
        aligned_buffer buf;
        bump::bump_allocator alloc{g_buffer_size, bump::flags::NONE};
        (void)alloc.adopt(buf.bytes.data(), buf.bytes.size(), bump::flags::KEEP);

        for (auto _ : state) {
            auto local = alloc.make_local(4096);
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                auto p = local.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
    }

    void bm_bump_cycle_private(benchmark::State& state) {
        aligned_buffer buf;
        bump::bump_allocator alloc{g_buffer_size, bump::flags::PRIVATE};
        (void)alloc.adopt(buf.bytes.data(), buf.bytes.size(), bump::flags::KEEP);

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                auto p = alloc.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
    }

    void bm_pmr_cycle(benchmark::State& state) {
        aligned_buffer buf;
        std::pmr::monotonic_buffer_resource mbr{
            buf.bytes.data(), buf.bytes.size(), std::pmr::null_memory_resource()
        };

        for (auto _ : state) {
            for (std::size_t i = 0; i < g_ops_per_cycle; ++i) {
                void* p = mbr.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
            mbr.release();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(g_ops_per_cycle));
    }

    void bm_bump_heap_growth(benchmark::State& state) {
        const auto total_allocs = static_cast<std::size_t>(state.range(0));
        bump::bump_allocator alloc{
            bump::bump_allocator::default_chunk_size,
            bump::flags::RETURN,
            bump::bump_allocator::default_max_chunk_size
        };

        for (auto _ : state) {
            for (std::size_t i = 0; i < total_allocs; ++i) {
                auto p = alloc.allocate(64, 16);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(total_allocs));
    }

    void bm_pmr_heap_growth(benchmark::State& state) {
        const auto total_allocs = static_cast<std::size_t>(state.range(0));
        std::pmr::monotonic_buffer_resource mbr{
            bump::bump_allocator::default_chunk_size, std::pmr::new_delete_resource()
        };

        for (auto _ : state) {
            for (std::size_t i = 0; i < total_allocs; ++i) {
                void* p = mbr.allocate(64, 16);
                benchmark::DoNotOptimize(p);
            }
            mbr.release();
            benchmark::ClobberMemory();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(total_allocs));
    }

    struct alloc_req {
        std::size_t size;
        std::size_t align;
    };

    const std::vector<alloc_req>& mixed_workload() {
        static const std::vector<alloc_req> ops = [] {
            std::mt19937_64 rng{0xBADC0FFEEULL};
            constexpr std::array<std::size_t, 5> aligns{1, 4, 8, 16, 64};
            std::uniform_int_distribution<std::size_t> size_dist{4, 256};
            std::uniform_int_distribution<std::size_t> align_dist{0, aligns.size() - 1};

            std::vector<alloc_req> v;
            v.reserve(4096);
            for (std::size_t i = 0; i < 4096; ++i) {
                v.push_back({size_dist(rng), aligns[align_dist(rng)]});
            }
            return v;
        }();
        return ops;
    }

    void bm_bump_mixed(benchmark::State& state) {
        const auto& ops = mixed_workload();
        alignas(64) std::array<std::byte, 1024 * 1024> arena{};
        bump::bump_allocator alloc{1024 * 1024, bump::flags::NONE};
        (void)alloc.adopt(arena.data(), arena.size(), bump::flags::KEEP);

        for (auto _ : state) {
            for (const auto& [sz, al] : ops) {
                auto p = alloc.allocate(sz, al);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(ops.size()));
    }

    void bm_bump_local_mixed(benchmark::State& state) {
        const auto& ops = mixed_workload();
        alignas(64) std::array<std::byte, 1024 * 1024> arena{};
        bump::bump_allocator alloc{1024 * 1024, bump::flags::NONE};
        (void)alloc.adopt(arena.data(), arena.size(), bump::flags::KEEP);

        for (auto _ : state) {
            auto local = alloc.make_local(4096);
            for (const auto& [sz, al] : ops) {
                auto p = local.allocate(sz, al);
                benchmark::DoNotOptimize(p);
            }
            alloc.reset();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(ops.size()));
    }

    void bm_pmr_mixed(benchmark::State& state) {
        const auto& ops = mixed_workload();
        alignas(64) std::array<std::byte, 1024 * 1024> arena{};
        std::pmr::monotonic_buffer_resource mbr{
            arena.data(), arena.size(), std::pmr::null_memory_resource()
        };

        for (auto _ : state) {
            for (const auto& [sz, al] : ops) {
                void* p = mbr.allocate(sz, al);
                benchmark::DoNotOptimize(p);
            }
            mbr.release();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(ops.size()));
    }

    void bm_bump_mt_shared(benchmark::State& state) {
        static bump::bump_allocator shared_alloc{1024 * 1024, bump::flags::RETURN};
        constexpr std::size_t batch = 256;

        for (auto _ : state) {
            for (std::size_t i = 0; i < batch; ++i) {
                auto p = shared_alloc.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batch));
    }

    void bm_bump_mt_local(benchmark::State& state) {
        static bump::bump_allocator shared_alloc{1024 * 1024, bump::flags::RETURN};
        auto local = shared_alloc.make_local(4096);
        constexpr std::size_t batch = 256;

        for (auto _ : state) {
            for (std::size_t i = 0; i < batch; ++i) {
                auto p = local.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batch));
    }

    void bm_pmr_synchronized_mt_shared(benchmark::State& state) {
        static std::pmr::synchronized_pool_resource shared_pmr{};
        constexpr std::size_t batch = 256;

        for (auto _ : state) {
            for (std::size_t i = 0; i < batch; ++i) {
                void* p = shared_pmr.allocate(32, 8);
                benchmark::DoNotOptimize(p);
            }
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(batch));
    }

    void bm_stl_vector_bump(benchmark::State& state) {
        const auto count = static_cast<std::size_t>(state.range(0));
        alignas(64) std::array<std::byte, 256 * 1024> arena{};
        bump::bump_allocator alloc{256 * 1024, bump::flags::NONE};
        (void)alloc.adopt(arena.data(), arena.size(), bump::flags::KEEP);

        for (auto _ : state) {
            {
                std::vector<std::uint64_t, bump::std_allocator<std::uint64_t>> vec{
                    bump::std_allocator<std::uint64_t>{alloc}
                };
                for (std::size_t i = 0; i < count; ++i) {
                    vec.push_back(i);
                }
                benchmark::DoNotOptimize(vec.data());
            }
            alloc.reset();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
    }

    void bm_stl_vector_pmr(benchmark::State& state) {
        const auto count = static_cast<std::size_t>(state.range(0));
        alignas(64) std::array<std::byte, 256 * 1024> arena{};
        std::pmr::monotonic_buffer_resource mbr{
            arena.data(), arena.size(), std::pmr::null_memory_resource()
        };

        for (auto _ : state) {
            {
                std::pmr::vector<std::uint64_t> vec{&mbr};
                for (std::size_t i = 0; i < count; ++i) {
                    vec.push_back(i);
                }
                benchmark::DoNotOptimize(vec.data());
            }
            mbr.release();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
    }

    void bm_stl_list_bump(benchmark::State& state) {
        const auto count = static_cast<std::size_t>(state.range(0));
        alignas(64) std::array<std::byte, 256 * 1024> arena{};
        bump::bump_allocator alloc{256 * 1024, bump::flags::NONE};
        (void)alloc.adopt(arena.data(), arena.size(), bump::flags::KEEP);

        for (auto _ : state) {
            {
                std::list<std::uint64_t, bump::std_allocator<std::uint64_t>> lst{
                    bump::std_allocator<std::uint64_t>{alloc}
                };
                for (std::size_t i = 0; i < count; ++i) {
                    lst.push_back(i);
                }
                benchmark::DoNotOptimize(&lst.back());
            }
            alloc.reset();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
    }

    void bm_stl_list_pmr(benchmark::State& state) {
        const auto count = static_cast<std::size_t>(state.range(0));
        alignas(64) std::array<std::byte, 256 * 1024> arena{};
        std::pmr::monotonic_buffer_resource mbr{
            arena.data(), arena.size(), std::pmr::null_memory_resource()
        };

        for (auto _ : state) {
            {
                std::pmr::list<std::uint64_t> lst{&mbr};
                for (std::size_t i = 0; i < count; ++i) {
                    lst.push_back(i);
                }
                benchmark::DoNotOptimize(&lst.back());
            }
            mbr.release();
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
    }

    void bm_stl_list_default(benchmark::State& state) {
        const auto count = static_cast<std::size_t>(state.range(0));

        for (auto _ : state) {
            std::list<std::uint64_t> lst;
            for (std::size_t i = 0; i < count; ++i) {
                lst.push_back(i);
            }
            benchmark::DoNotOptimize(&lst.back());
        }
        state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(count));
    }
} // namespace

BENCHMARK(bm_bump_adopted_small)->Arg(8)->Arg(32)->Arg(64);
BENCHMARK(bm_bump_local_small)->Arg(8)->Arg(32)->Arg(64);
BENCHMARK(bm_pmr_buffer_small)->Arg(8)->Arg(32)->Arg(64);

BENCHMARK(bm_bump_cycle_fast);
BENCHMARK(bm_bump_cycle_local);
BENCHMARK(bm_bump_cycle_private);
BENCHMARK(bm_pmr_cycle);

BENCHMARK(bm_bump_heap_growth)->Arg(2048)->Arg(16384);
BENCHMARK(bm_pmr_heap_growth)->Arg(2048)->Arg(16384);

BENCHMARK(bm_bump_mixed);
BENCHMARK(bm_bump_local_mixed);
BENCHMARK(bm_pmr_mixed);

BENCHMARK(bm_bump_mt_shared)->ThreadRange(1, 16)->RangeMultiplier(2);
BENCHMARK(bm_bump_mt_local)->ThreadRange(1, 16)->RangeMultiplier(2);
BENCHMARK(bm_pmr_synchronized_mt_shared)->ThreadRange(1, 16)->RangeMultiplier(2);

BENCHMARK(bm_stl_vector_bump)->Arg(1024);
BENCHMARK(bm_stl_vector_pmr)->Arg(1024);

BENCHMARK(bm_stl_list_bump)->Arg(1024);
BENCHMARK(bm_stl_list_pmr)->Arg(1024);
BENCHMARK(bm_stl_list_default)->Arg(1024);
/*
The MIT License (MIT)

Copyright © 2026 Maksym Matskevych

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/
#include <gtest/gtest.h>

#include "bumpalloc.h"

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using bump::bump_allocator;
using bump::error;
using bump::flags;

namespace {



std::byte* B(void* p) { return static_cast<std::byte*>(p); }
std::uintptr_t U(const void* p) { return reinterpret_cast<std::uintptr_t>(p); }

template <typename T>
T get(bump::result<T> r) {
    if (!r) throw std::runtime_error("allocator returned an error");
    return *r;
}

std::byte* alloc(bump_allocator& a, const std::size_t size, const std::size_t align = alignof(std::max_align_t)) {
    return B(get(a.allocate(size, align)));
}

bool is_aligned(const void* p, const std::size_t a) { return U(p) % a == 0; }

void fill(void* p, const std::size_t n, const unsigned char v) { std::memset(p, v, n); }

bool all_equal(const void* p, const std::size_t n, const unsigned char v) {
    const auto* b = static_cast<const unsigned char*>(p);
    return std::all_of(b, b + n, [v](const unsigned char c) { return c == v; });
}

std::uintptr_t brk_now() { return U(sbrk(0)); }

constexpr std::size_t k_header = bump::chunk::header_size;
constexpr std::uintptr_t kPad = bump_allocator::chunk_alignment - 1;

struct block {
    std::byte* p;
    std::size_t len;
    unsigned char pattern;
};

void expect_disjoint(std::vector<block> v) {
    std::ranges::sort(v, [](const block& a, const block& b) { return a.p < b.p; });
    for (std::size_t i = 1; i < v.size(); ++i) {
        if (v[i - 1].p + v[i - 1].len > v[i].p) {
            ADD_FAILURE() << "blocks " << i - 1 << " and " << i << " overlap";
            return;
        }
    }
}

void expect_patterns_intact(const std::vector<block>& v) {
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (!all_equal(v[i].p, v[i].len, v[i].pattern)) {
            ADD_FAILURE() << "block " << i << " was corrupted";
            return;
        }
    }
}

// Runs `fn` in a forked child so that:
//   * a crash / deadlock / abort fails one test instead of killing the whole run,
//   * program-break assertions are not disturbed by gtest's or other tests' mallocs,
//   * RLIMIT_DATA can be lowered without affecting later tests.
// gtest failures recorded inside the child (EXPECT_*) also fail the child.
bool child_passes(const std::function<bool()>& fn, const unsigned timeout_s = 10, const rlim_t data_limit = 0) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        alarm(timeout_s);
        if (data_limit != 0) {
            const rlimit rl{.rlim_cur = data_limit, .rlim_max = data_limit};
            setrlimit(RLIMIT_DATA, &rl);
        }
        bool ok = false;
        try {
            ok = fn() && !::testing::Test::HasFailure();
        } catch (...) {
        }
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return false;
    }
    if (WIFSIGNALED(st)) ADD_FAILURE() << "child killed by signal " << WTERMSIG(st) << " (SIGALRM = hang/deadlock)";
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

// Starts `n` threads behind a common start gate and joins them.
void run_threads(const int n, const std::function<void(int)>& body) {
    std::atomic<bool> go{false};
    std::vector<std::thread> ts;
    ts.reserve(n);
    for (int t = 0; t < n; ++t) {
        ts.emplace_back([&, t] {
            while (!go.load()) std::this_thread::yield();
            body(t);
        });
    }
    go = true;
    for (auto& t : ts) t.join();
}

template <std::size_t N>
struct alignas(16) adopt_buf {
    std::byte b[N]{};
    adopt_buf() { std::memset(b, 0xAA, N); }
};

static_assert(bump::chunk::header_size == 4 * sizeof(std::size_t));
static_assert(bump::chunk::header_size % 16 == 0);
static_assert(bump_allocator::chunk_alignment == 16);
static_assert(bump_allocator::default_chunk_size == 64u * 1024u);
static_assert(bump_allocator::max_request == std::numeric_limits<std::size_t>::max() / 2);



TEST(flags, underlying) {
    EXPECT_EQ(bump::to_underlying(flags::NONE), 0u);
    EXPECT_EQ(bump::to_underlying(flags::RETURN), 1u);
    EXPECT_EQ(bump::to_underlying(flags::KEEP), 2u);
    EXPECT_EQ(bump::to_underlying(flags::PRIVATE), 4u);
}

TEST(flags, bitwise) {
    constexpr flags rk = flags::RETURN | flags::KEEP;
    EXPECT_EQ(bump::to_underlying(rk), 3u);
    EXPECT_EQ(rk & flags::KEEP, flags::KEEP);
    EXPECT_EQ(rk & flags::PRIVATE, flags::NONE);
    EXPECT_EQ(rk ^ flags::KEEP, flags::RETURN);
    EXPECT_EQ(rk ^ rk, flags::NONE);
    EXPECT_EQ(rk & ~flags::RETURN, flags::KEEP);
    EXPECT_EQ(flags::NONE | flags::NONE, flags::NONE);
    EXPECT_EQ((flags::RETURN | flags::PRIVATE) | flags::KEEP, flags::RETURN | (flags::PRIVATE | flags::KEEP));
}

TEST(flags, has) {
    constexpr flags v = flags::RETURN | flags::PRIVATE;
    EXPECT_TRUE(bump::has(v, flags::RETURN));
    EXPECT_TRUE(bump::has(v, flags::PRIVATE));
    EXPECT_FALSE(bump::has(v, flags::KEEP));
    EXPECT_FALSE(bump::has(flags::NONE, flags::RETURN));
    EXPECT_FALSE(bump::has(v, flags::NONE));
}



TEST(detail, align_up) {
    using bump::detail::align_up;
    auto at = [](const std::uintptr_t v) { return reinterpret_cast<std::byte*>(v); };
    EXPECT_EQ(U(align_up(at(0x1000), 16)), 0x1000u);
    EXPECT_EQ(U(align_up(at(0x1001), 16)), 0x1010u);
    EXPECT_EQ(U(align_up(at(0x100F), 16)), 0x1010u);
    EXPECT_EQ(U(align_up(at(0x1010), 16)), 0x1010u);
    EXPECT_EQ(U(align_up(at(0x1001), 1)), 0x1001u);
    EXPECT_EQ(U(align_up(at(0x1001), 4096)), 0x2000u);
    EXPECT_EQ(U(align_up(at(0), 64)), 0u);
}

TEST(detail, align_down) {
    using bump::detail::align_down;
    auto at = [](const std::uintptr_t v) { return reinterpret_cast<std::byte*>(v); };
    EXPECT_EQ(U(align_down(at(0x1000), 16)), 0x1000u);
    EXPECT_EQ(U(align_down(at(0x100F), 16)), 0x1000u);
    EXPECT_EQ(U(align_down(at(0x101F), 16)), 0x1010u);
    EXPECT_EQ(U(align_down(at(0x1FFF), 4096)), 0x1000u);
    EXPECT_EQ(U(align_down(at(0x1234), 1)), 0x1234u);
}

TEST(detail, secure_zero_zeroes_only_the_range) {
    std::array<unsigned char, 64> buf{};
    buf.fill(0xFF);
    bump::detail::secure_zero(buf.data() + 8, 16);
    EXPECT_TRUE(all_equal(buf.data(), 8, 0xFF));
    EXPECT_TRUE(all_equal(buf.data() + 8, 16, 0x00));
    EXPECT_TRUE(all_equal(buf.data() + 24, 40, 0xFF));
}

TEST(detail, secure_zero_zero_size_noop) {
    std::array<unsigned char, 8> buf{};
    buf.fill(0x7E);
    bump::detail::secure_zero(buf.data(), 0);
    EXPECT_TRUE(all_equal(buf.data(), buf.size(), 0x7E));
    bump::detail::secure_zero(nullptr, 0);
}

TEST(detail, page_size) {
    const std::size_t ps = bump::detail::page_size();
    EXPECT_EQ(ps, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)));
    EXPECT_GE(ps, 512u);
    EXPECT_TRUE(std::has_single_bit(ps));
    EXPECT_EQ(bump::detail::page_size(), ps);  // cached, stable
}

TEST(detail, guard_releases_on_scope_exit) {
    // A guard that failed to unlock would hang; the child's alarm turns that into a failure.
    EXPECT_TRUE(child_passes(
        [] {
            bump::detail::spin_lock l;
            {
                bump::detail::guard g{l};
            }
            l.lock();
            l.unlock();
            return true;
        },
        5));
}

TEST(detail, spinlock_provides_mutual_exclusion) {
    EXPECT_TRUE(child_passes(
        [] {
            bump::detail::spin_lock l;
            long counter = 0;
            constexpr int kThreads = 4, kIters = 50'000;
            run_threads(kThreads, [&](int) {
                for (int i = 0; i < kIters; ++i) {
                    bump::detail::guard g{l};
                    ++counter;
                }
            });
            EXPECT_EQ(counter, static_cast<long>(kThreads) * kIters);
            return true;
        },
        60));
}



TEST(chunk, fill_initialises_header) {
    alignas(64) std::byte buf[256];
    std::memset(buf, 0xCD, sizeof buf);
    bump::chunk* c = bump::chunk::fill(buf, sizeof buf);
    EXPECT_EQ(static_cast<void*>(c), static_cast<void*>(buf));
    EXPECT_EQ(c->capacity().load(), sizeof buf - k_header);
    EXPECT_EQ(c->used().load(), 0u);
    EXPECT_EQ(c->next().load(), nullptr);
    EXPECT_EQ(c->free_flags().load(), 0u);
    EXPECT_EQ(static_cast<void*>(c->data()), static_cast<void*>(buf + k_header));
}

TEST(chunk, fields_live_at_expected_offsets) {
    alignas(64) std::byte buf[128] = {};
    bump::chunk* c = bump::chunk::fill(buf, sizeof buf);
    c->used().store(0x1111);
    c->free_flags().store(0x2222);
    auto* fake = reinterpret_cast<bump::chunk*>(buf + 64);
    c->next().store(fake);

    std::size_t w[4];
    std::memcpy(w, buf, sizeof w);
    EXPECT_EQ(w[0], sizeof buf - k_header);
    EXPECT_EQ(w[1], 0x1111u);
    EXPECT_EQ(w[2], U(fake));
    EXPECT_EQ(w[3], 0x2222u);
}

TEST(chunk, fill_does_not_write_outside_the_buffer) {
    alignas(64) std::byte storage[192];
    std::memset(storage, 0x5C, sizeof storage);
    bump::chunk::fill(storage + 64, 64);
    EXPECT_TRUE(all_equal(storage, 64, 0x5C));
    EXPECT_TRUE(all_equal(storage + 128, 64, 0x5C));
}

TEST(chunk, atomic_ref_cas_roundtrip) {
    alignas(64) std::byte buf[128];
    bump::chunk* c = bump::chunk::fill(buf, sizeof buf);
    const auto used = c->used();
    std::size_t expected = 0;
    EXPECT_TRUE(used.compare_exchange_strong(expected, 40));
    EXPECT_EQ(c->used().load(), 40u);
    expected = 0;
    EXPECT_FALSE(used.compare_exchange_strong(expected, 50));
    EXPECT_EQ(expected, 40u);
}



TEST(allocation, returns_writable_memory) {
    bump_allocator a;
    std::byte* p = alloc(a, 100);
    ASSERT_NE(p, nullptr);
    fill(p, 100, 0x5A);
    EXPECT_TRUE(all_equal(p, 100, 0x5A));
}

TEST(allocation, sequential_allocations_are_contiguous_with_align1) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 10, 1);
    std::byte* p2 = alloc(a, 20, 1);
    std::byte* p3 = alloc(a, 5, 1);
    EXPECT_EQ(p2, p1 + 10);
    EXPECT_EQ(p3, p2 + 20);
}

TEST(allocation, chunk_header_precedes_first_allocation_and_is_aligned) {
    bump_allocator a;
    const std::byte* p = alloc(a, 8, 1);
    EXPECT_TRUE(is_aligned(p - k_header, bump_allocator::chunk_alignment));
}

TEST(allocation, default_allocation_is_max_aligned) {
    bump_allocator a;
    for (std::size_t sz = 1; sz <= 100; ++sz) {
        const std::byte* p = alloc(a, sz);
        ASSERT_TRUE(is_aligned(p, alignof(std::max_align_t))) << "size " << sz;
    }
}

TEST(allocation, default_alignment_pads_between_odd_sizes) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 1);
    std::byte* p2 = alloc(a, 1);
    EXPECT_EQ(p2, p1 + 16);
}

TEST(allocation, zero_size_returns_distinct_non_null_pointers) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 0, 1);
    std::byte* p2 = alloc(a, 0, 1);
    std::byte* p3 = alloc(a, 0, 1);
    ASSERT_NE(p1, nullptr);
    EXPECT_NE(p1, p2);
    EXPECT_NE(p2, p3);
    EXPECT_EQ(p2, p1 + 1);
}

TEST(allocation, allocations_do_not_overlap_and_keep_their_contents) {
    bump_allocator a;
    std::vector<block> blocks;
    for (int i = 0; i < 500; ++i) {
        const std::size_t sz = 1 + (i * 7) % 90;
        std::byte* p = alloc(a, sz, 1);
        const auto pat = static_cast<unsigned char>(i);
        fill(p, sz, pat);
        blocks.push_back({.p = p, .len = sz, .pattern = pat});
    }
    expect_disjoint(blocks);
    expect_patterns_intact(blocks);
}

TEST(local_allocator, batches_small_allocations_and_preserves_contents) {
    bump_allocator a{4096, flags::RETURN};
    auto local = a.make_local();
    std::vector<block> blocks;
    blocks.reserve(2000);

    for (int i = 0; i < 2000; ++i) {
        constexpr std::size_t len = 24;
        std::byte* p = B(get(local.allocate(len, 8)));
        const auto pattern = static_cast<unsigned char>(i);
        fill(p, len, pattern);
        blocks.push_back({.p = p, .len = len, .pattern = pattern});
    }

    expect_disjoint(blocks);
    expect_patterns_intact(blocks);
}

TEST(local_allocator, deallocate_rewinds_last_allocation_in_current_buffer) {
    bump_allocator a{4096, flags::RETURN};
    auto local = a.make_local();
    std::byte* p1 = B(get(local.allocate(32, 1)));
    std::byte* p2 = B(get(local.allocate(64, 1)));
    local.deallocate(p2, 64);
    EXPECT_EQ(B(get(local.allocate(64, 1))), p2);
    EXPECT_EQ(B(get(local.allocate(8, 1))), p2 + 64);
    EXPECT_NE(p1, p2);
}

TEST(local_allocator, falls_back_for_large_and_over_aligned_requests) {
    bump_allocator a{4096, flags::RETURN};
    auto local = a.make_local();

    std::byte* over_aligned = B(get(local.allocate(32, 64)));
    EXPECT_TRUE(is_aligned(over_aligned, 64));

    std::byte* large = B(get(local.allocate(4096, 1)));
    fill(large, 4096, 0xA5);
    EXPECT_TRUE(all_equal(large, 4096, 0xA5));

    EXPECT_NE(B(get(local.allocate(16, 1))), nullptr);
}

TEST(local_allocator, custom_buffer_size_is_clamped_to_parent_chunk_capacity) {
    bump_allocator a{256, flags::RETURN};
    auto local = a.make_local(1u << 20);
    EXPECT_LE(local.buffer_size(), 256u - k_header);
    std::byte* p = B(get(local.allocate(64, 1)));
    EXPECT_NE(p, nullptr);
}

TEST(allocation, constructible_with_all_parameter_combinations) {
    bump_allocator a1;
    bump_allocator a2{4096};
    bump_allocator a3{4096, flags::RETURN};
    bump_allocator a4{4096, flags::NONE};
    bump_allocator a5{4096, flags::RETURN | flags::PRIVATE | flags::KEEP};
    for (bump_allocator* a : {&a1, &a2, &a3, &a4, &a5}) {
        ASSERT_NE(alloc(*a, 24), nullptr);
    }
}



TEST(errors, non_power_of_two_alignment_is_rejected) {
    bump_allocator a;
    for (std::size_t bad : {0u, 3u, 5u, 6u, 7u, 9u, 12u, 24u, 100u, 1000u}) {
        auto r = a.allocate(16, bad);
        ASSERT_FALSE(r.has_value()) << "align " << bad;
        EXPECT_EQ(r.error(), error::bad_alignment) << "align " << bad;
    }
}

TEST(errors, bad_alignment_wins_over_bad_size) {
    bump_allocator a;
    auto r = a.allocate(std::numeric_limits<std::size_t>::max(), 3);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), error::bad_alignment);
}

TEST(errors, oversized_requests_are_rejected_without_touching_the_heap) {
    // Child: if the rejection is missing the allocator would try to sbrk an absurd amount.
    EXPECT_TRUE(child_passes([] {
        bump_allocator a;
        const auto before = brk_now();
        constexpr std::size_t mx = bump_allocator::max_request;
        for (std::size_t sz : {std::numeric_limits<std::size_t>::max(), mx + 1, mx, mx / 2, std::size_t{1} << 62}) {
            auto r = a.allocate(sz, 1);
            EXPECT_FALSE(r.has_value()) << "size " << sz;
            if (!r) EXPECT_EQ(r.error(), error::bad_size) << "size " << sz;
        }
        EXPECT_EQ(brk_now(), before);
        return true;
    }));
}

TEST(errors, huge_alignment_is_rejected) {
    bump_allocator a;
    for (int shift : {62, 63}) {
        auto r = a.allocate(1, std::size_t{1} << shift);
        ASSERT_FALSE(r.has_value()) << "shift " << shift;
        EXPECT_EQ(r.error(), error::bad_size) << "shift " << shift;
    }
}

TEST(errors, failed_allocation_leaves_allocator_usable) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 16, 1);
    EXPECT_FALSE(a.allocate(16, 3).has_value());
    EXPECT_FALSE(a.allocate(std::numeric_limits<std::size_t>::max()).has_value());
    std::byte* p2 = alloc(a, 16, 1);
    EXPECT_EQ(p2, p1 + 16);
}

TEST(errors, allocate_as_rejects_count_overflow) {
    bump_allocator a;
    auto r = a.allocate_as<std::uint64_t>(bump_allocator::max_request / sizeof(std::uint64_t) + 1);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), error::bad_size);

    auto r2 = a.allocate_as<char>(bump_allocator::max_request + 1);
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error(), error::bad_size);

    // count * sizeof(T) wraps around to a small number
    auto r3 = a.allocate_as<std::uint64_t>(std::numeric_limits<std::size_t>::max());
    ASSERT_FALSE(r3.has_value());
    EXPECT_EQ(r3.error(), error::bad_size);

    auto r4 = a.allocate_as<std::uint64_t>((std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t)) + 2);
    ASSERT_FALSE(r4.has_value());
    EXPECT_EQ(r4.error(), error::bad_size);
}

TEST(errors, program_break_exhaustion_reports_out_of_memory_and_allocator_recovers) {
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
    GTEST_SKIP() << "RLIMIT_DATA is not meaningful under sanitizers";
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
    GTEST_SKIP() << "RLIMIT_DATA is not meaningful under sanitizers";
#  endif
#endif
    EXPECT_TRUE(child_passes(
        [] {
            bump_allocator a;
            const auto before = brk_now();
            auto r = a.allocate(std::size_t{1} << 34, 1);
            EXPECT_FALSE(r.has_value());
            if (!r) EXPECT_EQ(r.error(), error::out_of_memory);
            EXPECT_LE(brk_now(), before + kPad) << "failed request must not leak break space";

            const auto ok = a.allocate(1000, 1);
            EXPECT_TRUE(ok.has_value()) << "allocator must stay usable after OOM";
            if (ok) {
                fill(*ok, 1000, 0x42);
                EXPECT_TRUE(all_equal(*ok, 1000, 0x42));
            }
            return true;
        },
        10, 256ull << 20));
}

TEST(errors, size_plus_alignment_overflow_is_rejected_not_wrapped) {
    EXPECT_TRUE(child_passes([] {
        bump_allocator a;
        const auto r = a.allocate(bump_allocator::max_request, std::size_t{1} << 63);
        EXPECT_FALSE(r.has_value());
        if (!r) EXPECT_EQ(r.error(), error::bad_size);
        return true;
    }));
}



TEST(alignment, every_power_of_two_up_to_4096) {
    for (const std::size_t chunk : {std::size_t{0}, std::size_t{256}, std::size_t{4096}, std::size_t{65536}}) {
        bump_allocator a{chunk};
        for (std::size_t align = 1; align <= 4096; align <<= 1) {
            for (const std::size_t size : {1u, 7u, 16u, 33u, 200u}) {
                std::byte* p = alloc(a, size, align);
                ASSERT_TRUE(is_aligned(p, align)) << "chunk " << chunk << " align " << align << " size " << size;
                fill(p, size, 0x11);
            }
        }
    }
}

TEST(alignment, alignment_larger_than_chunk_size_uses_large_path) {
    bump_allocator a{1024};
    std::byte* p = alloc(a, 8, 8192);
    EXPECT_TRUE(is_aligned(p, 8192));
    fill(p, 8, 0x77);
}

TEST(alignment, mixed_alignment_sequence_preserves_earlier_allocations) {
    bump_allocator a;
    std::byte* a1 = alloc(a, 3, 1);
    fill(a1, 3, 0xA1);
    std::byte* a2 = alloc(a, 5, 64);
    fill(a2, 5, 0xA2);
    std::byte* a3 = alloc(a, 9, 2);
    fill(a3, 9, 0xA3);
    std::byte* a4 = alloc(a, 17, 256);
    fill(a4, 17, 0xA4);
    EXPECT_TRUE(all_equal(a1, 3, 0xA1));
    EXPECT_TRUE(all_equal(a2, 5, 0xA2));
    EXPECT_TRUE(all_equal(a3, 9, 0xA3));
    EXPECT_TRUE(all_equal(a4, 17, 0xA4));
    EXPECT_TRUE(is_aligned(a2, 64));
    EXPECT_TRUE(is_aligned(a4, 256));
}



TEST(chunks, minimum_chunk_size_is_clamped) {
    bump_allocator a{0};
    std::byte* p1 = alloc(a, 32, 1);
    std::byte* p2 = alloc(a, 32, 1);
    std::byte* p3 = alloc(a, 32, 1);
    EXPECT_EQ(p2, p1 + 32);
    EXPECT_EQ(p3, p1 + 64);
    std::byte* p4 = alloc(a, 1, 1);
    EXPECT_GE(p4, p1 + 96);
}

TEST(chunks, exact_fit_fills_chunk_without_waste) {
    bump_allocator a{1024};
    std::byte* p1 = alloc(a, 400, 1);
    std::byte* p2 = alloc(a, 400, 1);
    std::byte* p3 = alloc(a, 192, 1);
    EXPECT_EQ(p2, p1 + 400);
    EXPECT_EQ(p3, p2 + 400);
    std::byte* p4 = alloc(a, 1, 1);
    EXPECT_GE(p4, p1 + 992);
}

TEST(chunks, one_byte_over_capacity_spills_to_a_new_chunk) {
    bump_allocator a{1024};
    std::byte* p1 = alloc(a, 400, 1);
    std::byte* p2 = alloc(a, 400, 1);
    std::byte* p3 = alloc(a, 193, 1);
    fill(p1, 400, 1);
    fill(p2, 400, 2);
    fill(p3, 193, 3);
    EXPECT_EQ(p2, p1 + 400);
    EXPECT_GE(p3, p1 + 992);
    EXPECT_TRUE(all_equal(p1, 400, 1));
    EXPECT_TRUE(all_equal(p2, 400, 2));
    EXPECT_TRUE(all_equal(p3, 193, 3));
}



TEST(large, boundary_between_small_and_large) {
    {
        bump_allocator a{1024};
        std::byte* x = alloc(a, 480, 1);
        std::byte* y = alloc(a, 1, 1);
        EXPECT_EQ(y, x + 480);
    }
    {
        bump_allocator a{1024};
        std::byte* x = alloc(a, 481, 1);
        std::byte* y = alloc(a, 1, 1);
        EXPECT_NE(y, x + 481);
    }
}

TEST(large, does_not_disturb_current_chunk) {
    bump_allocator a{1024};
    std::byte* s1 = alloc(a, 100, 1);
    std::byte* big = alloc(a, 5000, 1);
    std::byte* s2 = alloc(a, 100, 1);
    EXPECT_EQ(s2, s1 + 100);
    fill(big, 5000, 0xEE);
    EXPECT_TRUE(all_equal(big, 5000, 0xEE));
    EXPECT_TRUE(big < s1 || big >= s1 + 992);
}

TEST(large, exact_requested_size_is_usable) {
    bump_allocator a{1024};
    for (const std::size_t sz : {481u, 1000u, 4096u, 100000u, 1u << 20}) {
        std::byte* p = alloc(a, sz, 1);
        fill(p, sz, 0x42);
        ASSERT_TRUE(all_equal(p, sz, 0x42)) << sz;
    }
}

TEST(large, respects_alignment_and_is_writable) {
    bump_allocator a{1024};
    for (std::size_t align : {1u, 16u, 64u, 4096u, 65536u}) {
        std::byte* p = alloc(a, 3000, align);
        ASSERT_TRUE(is_aligned(p, align)) << align;
        fill(p, 3000, 0x3C);
        EXPECT_TRUE(all_equal(p, 3000, 0x3C));
    }
}

TEST(large, default_chunk_size_threshold) {
    bump_allocator a;
    constexpr std::size_t limit = bump_allocator::default_chunk_size / 2 - k_header;
    std::byte* x = alloc(a, limit, 1);
    std::byte* y = alloc(a, 1, 1);
    EXPECT_EQ(y, x + limit);
    std::byte* z = alloc(a, limit + 1, 1);
    std::byte* w = alloc(a, 1, 1);
    EXPECT_EQ(w, y + 1);
    fill(z, limit + 1, 0x01);
}



TEST(typed, allocate_as_returns_aligned_array) {
    bump_allocator a;
    auto* ints = get(a.allocate_as<std::uint32_t>(100));
    EXPECT_TRUE(is_aligned(ints, alignof(std::uint32_t)));
    for (std::uint32_t i = 0; i < 100; ++i) ints[i] = i * 3;
    for (std::uint32_t i = 0; i < 100; ++i) ASSERT_EQ(ints[i], i * 3);
}

TEST(typed, allocate_as_defaults_to_one_element) {
    bump_allocator a;
    auto* p1 = get(a.allocate_as<std::uint64_t>());
    auto* p2 = get(a.allocate_as<std::uint64_t>());
    EXPECT_EQ(p2, p1 + 1);
}

TEST(typed, allocate_as_zero_elements_is_non_null) {
    bump_allocator a;
    EXPECT_NE(get(a.allocate_as<int>(0)), nullptr);
}

TEST(typed, allocate_as_honours_over_aligned_types) {
    struct alignas(128) Wide {
        char c[128];
    };
    bump_allocator a;
    auto* w = get(a.allocate_as<Wide>(3));
    EXPECT_TRUE(is_aligned(w, 128));
}

TEST(typed, allocate_as_large_array) {
    bump_allocator a;
    auto* d = get(a.allocate_as<double>(100'000));  // 800 KB: large path
    d[0] = 1.5;
    d[99'999] = 2.5;
    EXPECT_EQ(d[0], 1.5);
    EXPECT_EQ(d[99'999], 2.5);
}

TEST(typed, create_constructs_in_place_and_forwards_arguments) {
    struct point {
        int x, y;
        point(const int a, const int b) : x(a), y(b) {}
    };
    bump_allocator a;
    const point* p = get(a.create<point>(3, 4));
    EXPECT_EQ(p->x, 3);
    EXPECT_EQ(p->y, 4);

    const auto* pr = get(a.create<std::pair<int, double>>(7, 2.5));
    EXPECT_EQ(pr->first, 7);
    EXPECT_EQ(pr->second, 2.5);
}

TEST(typed, create_with_no_args_value_initialises_over_dirty_memory) {
    struct plain {
        int a;
        long b;
    };
    bump_allocator a{bump_allocator::default_chunk_size, flags::RETURN};  // non-private: freed memory is NOT wiped
    std::byte* raw = alloc(a, sizeof(plain), alignof(plain));
    fill(raw, sizeof(plain), 0xFF);
    a.deallocate(raw, sizeof(plain));

    const plain* z = get(a.create<plain>());
    ASSERT_EQ(static_cast<const void*>(z), static_cast<const void*>(raw)) << "precondition: memory was recycled";
    EXPECT_EQ(z->a, 0);
    EXPECT_EQ(z->b, 0);
}

TEST(typed, create_respects_type_alignment) {
    struct alignas(64) cacheline {
        int v;
        explicit cacheline(const int x) : v(x) {}
    };
    bump_allocator a;
    const cacheline* c = get(a.create<cacheline>(9));
    EXPECT_TRUE(is_aligned(c, 64));
    EXPECT_EQ(c->v, 9);
}

TEST(typed, create_forwards_move_only_arguments) {
    struct owner {
        std::unique_ptr<int> p;
        explicit owner(std::unique_ptr<int> q) : p(std::move(q)) {}
    };
    bump_allocator a;
    owner* o = get(a.create<owner>(std::make_unique<int>(99)));
    EXPECT_EQ(*o->p, 99);
    o->~owner();
}



TEST(deallocate, nullptr_is_noop) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 32, 1);
    a.deallocate(nullptr, 32);
    std::byte* p2 = alloc(a, 32, 1);
    EXPECT_EQ(p2, p1 + 32);
}

TEST(deallocate, with_no_chunks_is_noop) {
    bump_allocator a{4096, flags::RETURN};
    int x = 0;
    a.deallocate(&x, sizeof x);
    EXPECT_NE(alloc(a, 8), nullptr);
}

TEST(deallocate, last_allocation_is_reclaimed) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 32, 1);
    a.deallocate(p1, 32);
    std::byte* p2 = alloc(a, 32, 1);
    EXPECT_EQ(p1, p2);
}

TEST(deallocate, lifo_order_reclaims_everything) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 24, 1);
    std::byte* p2 = alloc(a, 40, 1);
    std::byte* p3 = alloc(a, 8, 1);
    a.deallocate(p3, 8);
    a.deallocate(p2, 40);
    a.deallocate(p1, 24);
    EXPECT_EQ(alloc(a, 1, 1), p1);
}

TEST(deallocate, non_last_allocation_is_not_reclaimed) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 32, 1);
    std::byte* p2 = alloc(a, 32, 1);
    a.deallocate(p1, 32);
    std::byte* p3 = alloc(a, 32, 1);
    EXPECT_EQ(p3, p2 + 32);
}

TEST(deallocate, wrong_size_is_not_reclaimed) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 32, 1);
    a.deallocate(p1, 16);
    EXPECT_EQ(alloc(a, 1, 1), p1 + 32);
}

TEST(deallocate, double_deallocate_does_not_underflow_or_corrupt_neighbours) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 32, 1);
    fill(p1, 32, 0x61);
    std::byte* p2 = alloc(a, 32, 1);
    a.deallocate(p2, 32);
    a.deallocate(p2, 32);  // second free must be ignored
    std::byte* p3 = alloc(a, 32, 1);
    EXPECT_EQ(p3, p2);
    EXPECT_TRUE(all_equal(p1, 32, 0x61));
}

TEST(deallocate, zero_size_matches_zero_size_allocation) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 0, 1);
    a.deallocate(p1, 0);
    EXPECT_EQ(alloc(a, 0, 1), p1);
}

TEST(deallocate, repeated_alloc_free_cycle_does_not_grow) {
    bump_allocator a{1024};
    std::byte* first = alloc(a, 100, 1);
    a.deallocate(first, 100);
    for (int i = 0; i < 100'000; ++i) {
        std::byte* p = alloc(a, 100, 1);
        ASSERT_EQ(p, first);
        a.deallocate(p, 100);
    }
}

TEST(deallocate, padded_allocation_can_be_reclaimed_and_repeated) {
    bump_allocator a;
    alloc(a, 1, 1);
    std::byte* p = alloc(a, 16, 64);
    a.deallocate(p, 16);
    EXPECT_EQ(alloc(a, 16, 64), p);
}

TEST(deallocate, block_from_older_chunk_is_ignored) {
    bump_allocator a{256};
    std::byte* old_block = alloc(a, 90, 1);
    alloc(a, 90, 1);
    std::byte* q1 = alloc(a, 90, 1);
    a.deallocate(old_block, 90);
    std::byte* q2 = alloc(a, 1, 1);
    EXPECT_EQ(q2, q1 + 90);
}

TEST(deallocate, large_block_is_ignored) {
    bump_allocator a{1024};
    std::byte* s1 = alloc(a, 10, 1);
    std::byte* big = alloc(a, 5000, 1);
    a.deallocate(big, 5000);
    EXPECT_EQ(alloc(a, 1, 1), s1 + 10);
}

TEST(deallocate, private_allocator_zeroes_freed_memory) {
    bump_allocator a;
    std::byte* p = alloc(a, 64, 1);
    fill(p, 64, 0xAB);
    a.deallocate(p, 64);
    EXPECT_TRUE(all_equal(p, 64, 0x00));
}

TEST(deallocate, private_allocator_zeroes_even_when_not_reclaimable) {
    bump_allocator a;
    std::byte* p1 = alloc(a, 64, 1);
    alloc(a, 64, 1);
    fill(p1, 64, 0xAB);
    a.deallocate(p1, 64);
    EXPECT_TRUE(all_equal(p1, 64, 0x00));
}

TEST(deallocate, non_private_allocator_does_not_zero) {
    bump_allocator a{bump_allocator::default_chunk_size, flags::RETURN};
    std::byte* p = alloc(a, 64, 1);
    fill(p, 64, 0xAB);
    a.deallocate(p, 64);
    EXPECT_TRUE(all_equal(p, 64, 0xAB));
}

TEST(deallocate, only_freed_range_is_zeroed) {
    bump_allocator a;
    std::byte* p = alloc(a, 64, 1);
    fill(p, 64, 0xCC);
    a.deallocate(p + 16, 32);
    EXPECT_TRUE(all_equal(p, 16, 0xCC));
    EXPECT_TRUE(all_equal(p + 16, 32, 0x00));
    EXPECT_TRUE(all_equal(p + 48, 16, 0xCC));
}



TEST(adopt, rejects_null_buffer) {
    bump_allocator a;
    auto r = a.adopt(nullptr, 1024);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), error::bad_size);
}

TEST(adopt, rejects_buffer_not_larger_than_header) {
    adopt_buf<128> buf;
    bump_allocator a;
    for (std::size_t len : {0u, 1u, 16u, 31u, 32u}) {
        auto r = a.adopt(buf.b, len);
        ASSERT_FALSE(r.has_value()) << len;
        EXPECT_EQ(r.error(), error::bad_size) << len;
    }
    EXPECT_TRUE(all_equal(buf.b, 128, 0xAA)) << "rejected adopt must not touch the buffer";
}

TEST(adopt, accepts_minimal_buffer_and_spills_to_heap_when_too_small) {
    adopt_buf<128> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, k_header + 1).has_value());
    std::byte* p = alloc(a, 1, 1);
    EXPECT_EQ(p, buf.b + k_header);
    std::byte* q = alloc(a, 2, 1);  // does not fit in the 1-byte capacity
    EXPECT_TRUE(q < buf.b || q >= buf.b + k_header + 1);
    fill(q, 2, 0x01);
}

TEST(adopt, rejects_misaligned_buffer) {
    adopt_buf<256> buf;
    bump_allocator a;
    for (std::size_t off : {1u, 2u, 4u, 8u, 15u}) {
        auto r = a.adopt(buf.b + off, 128);
        ASSERT_FALSE(r.has_value()) << off;
        EXPECT_EQ(r.error(), error::bad_alignment) << off;
    }
    EXPECT_TRUE(all_equal(buf.b, 256, 0xAA)) << "rejected adopt must not touch the buffer";
    EXPECT_TRUE(a.adopt(buf.b + 16, 128).has_value());
}

TEST(adopt, rejects_absurd_length_before_touching_the_buffer) {
    // Child: touching address 16 would segfault the whole test binary.
    EXPECT_TRUE(child_passes([] {
        bump_allocator a;
        auto r = a.adopt(reinterpret_cast<void*>(std::uintptr_t{16}), std::numeric_limits<std::size_t>::max());
        EXPECT_FALSE(r.has_value());
        if (!r) EXPECT_EQ(r.error(), error::bad_size);
        return true;
    }));
}

TEST(adopt, allocations_come_from_adopted_buffer) {
    adopt_buf<512> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p1 = alloc(a, 100, 1);
    std::byte* p2 = alloc(a, 100, 1);
    EXPECT_EQ(p1, buf.b + k_header);
    EXPECT_EQ(p2, p1 + 100);
}

TEST(adopt, capacity_is_buffer_minus_header) {
    adopt_buf<512> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    constexpr std::size_t cap = sizeof buf.b - k_header;
    std::byte* p = alloc(a, cap, 1);
    EXPECT_EQ(p, buf.b + k_header);
    const std::byte* q = alloc(a, 1, 1);
    EXPECT_TRUE(q < buf.b || q >= buf.b + sizeof buf.b);
}

TEST(adopt, writes_stay_inside_the_buffer) {
    alignas(16) static std::byte storage[256 + 64];
    std::memset(storage, 0x5C, sizeof storage);
    std::byte* buf = storage + 32;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf, 256).has_value());
    std::byte* p = alloc(a, 256 - k_header, 1);
    fill(p, 256 - k_header, 0x00);
    EXPECT_TRUE(all_equal(storage, 32, 0x5C));
    EXPECT_TRUE(all_equal(buf + 256, 32, 0x5C));
}

TEST(adopt, over_aligned_allocation_from_adopted_buffer) {
    adopt_buf<1024> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    const std::byte* p = alloc(a, 8, 64);
    EXPECT_TRUE(is_aligned(p, 64));
    EXPECT_TRUE(p >= buf.b && p < buf.b + sizeof buf.b);
}

TEST(adopt, most_recently_adopted_buffer_serves_allocations) {
    adopt_buf<256> b1, b2;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(b1.b, sizeof b1.b).has_value());
    ASSERT_TRUE(a.adopt(b2.b, sizeof b2.b).has_value());
    EXPECT_EQ(alloc(a, 8, 1), b2.b + k_header);
}

TEST(adopt, adopting_after_heap_chunk_exists_takes_priority) {
    bump_allocator a;
    std::byte* heap = alloc(a, 16, 1);
    adopt_buf<256> buf;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p = alloc(a, 16, 1);
    EXPECT_EQ(p, buf.b + k_header);
    EXPECT_NE(heap, p);
}

TEST(adopt, return_flag_is_ignored_so_stack_buffers_are_never_released) {
    // Child: releasing a stack buffer (free / sbrk shrink / madvise) would crash or move the break.
    EXPECT_TRUE(child_passes([] {
        adopt_buf<256> buf;
        const auto before = brk_now();
        {
            bump_allocator a;
            EXPECT_TRUE(a.adopt(buf.b, sizeof buf.b, flags::RETURN | flags::KEEP).has_value());
            alloc(a, 100, 1);
            a.reset();
            alloc(a, 100, 1);
        }
        EXPECT_EQ(brk_now(), before);
        fill(buf.b, sizeof buf.b, 0x00);  // buffer must still be ours and writable
        return true;
    }));
}

TEST(adopt, destructor_does_not_touch_adopted_buffer) {
    adopt_buf<256> buf;
    {
        bump_allocator a;
        ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
        std::byte* p = alloc(a, 64, 1);
        fill(p, 64, 0x33);
    }
    EXPECT_TRUE(all_equal(buf.b + k_header, 64, 0x33));
}

TEST(adopt, many_buffers_then_heap_fallback_keeps_everything_disjoint_and_intact) {
    std::vector<std::unique_ptr<adopt_buf<128>>> bufs;
    bump_allocator a;
    for (int i = 0; i < 8; ++i) {
        bufs.push_back(std::make_unique<adopt_buf<128>>());
        ASSERT_TRUE(a.adopt(bufs.back()->b, 128).has_value());
    }
    std::vector<block> blocks;
    for (int i = 0; i < 100; ++i) {
        std::byte* p = alloc(a, 24);
        const auto pat = static_cast<unsigned char>(i + 1);
        fill(p, 24, pat);
        blocks.push_back({.p = p, .len = 24, .pattern = pat});
    }
    expect_disjoint(blocks);
    expect_patterns_intact(blocks);
}



TEST(reset, on_empty_allocator_is_safe) {
    bump_allocator a;
    a.reset();
    a.reset();
    EXPECT_NE(alloc(a, 8), nullptr);
}

TEST(reset, allocator_is_usable_after_reset) {
    bump_allocator a{1024};
    for (int round = 0; round < 20; ++round) {
        std::vector<block> blocks;
        for (int i = 0; i < 50; ++i) {
            const std::size_t sz = 1 + (i * 37) % 700;
            std::byte* p = alloc(a, sz, 1);
            const auto pat = static_cast<unsigned char>(round * 50 + i);
            fill(p, sz, pat);
            blocks.push_back({p, sz, pat});
        }
        expect_disjoint(blocks);
        expect_patterns_intact(blocks);
        a.reset();
    }
}

TEST(reset, adopted_buffer_is_rewound_and_reused) {
    adopt_buf<512> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p1 = alloc(a, 200, 1);
    std::byte* p2 = alloc(a, 100, 1);
    a.reset();
    EXPECT_EQ(alloc(a, 200, 1), p1);
    EXPECT_EQ(alloc(a, 100, 1), p2);
}

TEST(reset, adopted_buffer_can_be_reset_repeatedly) {
    adopt_buf<512> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    for (int i = 0; i < 1000; ++i) {
        std::byte* p = alloc(a, 400, 1);
        ASSERT_EQ(p, buf.b + k_header) << i;
        a.reset();
    }
}

TEST(reset, private_allocator_wipes_used_part_of_kept_buffer) {
    bump_allocator a;
    adopt_buf<512> buf;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p = alloc(a, 100, 1);
    fill(p, 100, 0xFE);
    a.reset();
    EXPECT_TRUE(all_equal(p, 100, 0x00));
    EXPECT_TRUE(all_equal(p + 100, 100, 0xAA));  // unused tail untouched
}

TEST(reset, non_private_allocator_leaves_kept_buffer_contents) {
    adopt_buf<512> buf;
    bump_allocator a{bump_allocator::default_chunk_size, flags::RETURN};
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p = alloc(a, 100, 1);
    fill(p, 100, 0xFE);
    a.reset();
    EXPECT_TRUE(all_equal(p, 100, 0xFE));
    EXPECT_EQ(alloc(a, 100, 1), p);
}

TEST(reset, adopted_buffer_without_keep_is_dropped_on_reset) {
    adopt_buf<512> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b, flags::NONE).has_value());
    std::byte* p1 = alloc(a, 8, 1);
    EXPECT_EQ(p1, buf.b + k_header);
    a.reset();
    const std::byte* p2 = alloc(a, 8, 1);
    EXPECT_TRUE(p2 < buf.b || p2 >= buf.b + sizeof buf.b);
}

TEST(reset, kept_buffer_survives_large_and_heap_chunks_being_discarded) {
    adopt_buf<512> buf;
    bump_allocator a{1024};
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    std::byte* p1 = alloc(a, 100, 1);
    alloc(a, 5000, 1);
    alloc(a, 470, 1);
    alloc(a, 3000, 1);
    a.reset();
    EXPECT_EQ(alloc(a, 100, 1), p1);
}

TEST(reset, multiple_kept_buffers_do_not_break_the_allocator) {
    adopt_buf<256> b1, b2, b3;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(b1.b, sizeof b1.b).has_value());
    ASSERT_TRUE(a.adopt(b2.b, sizeof b2.b).has_value());
    ASSERT_TRUE(a.adopt(b3.b, sizeof b3.b).has_value());
    a.reset();
    const std::byte* p = alloc(a, 8, 1);
    const bool in_b1 = p == b1.b + k_header, in_b2 = p == b2.b + k_header, in_b3 = p == b3.b + k_header;
    EXPECT_TRUE(in_b1 || in_b2 || in_b3);
}

TEST(reset, repeated_reset_without_allocation_is_safe) {
    adopt_buf<256> buf;
    bump_allocator a;
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    for (int i = 0; i < 10; ++i) a.reset();
    EXPECT_EQ(alloc(a, 8, 1), buf.b + k_header);
}

TEST(reset, same_heap_addresses_are_handed_back_after_a_full_cycle) {
    // Child: relies on the break shrinking and regrowing at the same spot; no stray mallocs allowed.
    EXPECT_TRUE(child_passes([] {
        bump_allocator a{4096};
        std::byte* first = alloc(a, 64, 1);
        a.reset();
        std::byte* second = alloc(a, 64, 1);
        EXPECT_EQ(first, second);
        return true;
    }));
}


// Every test here runs in a forked child so malloc activity in the test runner cannot move the
// program break underneath the assertions.

TEST(brk, chunk_is_taken_from_and_returned_to_the_program_break) {
    EXPECT_TRUE(child_passes([] {
        const std::uintptr_t before = brk_now();
        std::uintptr_t during;
        {
            bump_allocator a{1u << 20};
            (void)get(a.allocate(100));
            during = brk_now();
        }
        const std::uintptr_t after = brk_now();
        EXPECT_GE(during, before + (1u << 20));
        EXPECT_GE(after, before);
        EXPECT_LE(after, before + kPad);
        return true;
    }));
}

TEST(brk, chunks_are_released_in_address_order_so_the_break_fully_shrinks) {
    EXPECT_TRUE(child_passes([] {
        const std::uintptr_t before = brk_now();
        {
            bump_allocator a{256};
            for (int i = 0; i < 30; ++i) {
                (void)get(a.allocate(50, 1));
                (void)get(a.allocate(200, 1));
            }
        }
        EXPECT_LE(brk_now(), before + kPad);
        return true;
    }));
}

TEST(brk, reset_returns_memory) {
    EXPECT_TRUE(child_passes([] {
        const std::uintptr_t before = brk_now();
        bump_allocator a{512};
        for (int i = 0; i < 20; ++i) {
            (void)get(a.allocate(60, 1));
            (void)get(a.allocate(900, 1));
        }
        EXPECT_GT(brk_now(), before);
        a.reset();
        EXPECT_LE(brk_now(), before + kPad);
        return true;
    }));
}

TEST(brk, chunk_below_foreign_break_user_is_not_shrunk_away) {
    // Regression for release(): when the chunk is NOT at the top of the break, sbrk(-len) must not
    // run, or it would unmap whoever allocated above us (here: a raw sbrk user).
    EXPECT_TRUE(child_passes([] {
        constexpr std::size_t flen = 16 * 1024;
        std::byte* foreign;
        {
            bump_allocator a{1u << 16};
            fill(alloc(a, 100, 1), 100, 0x11);
            void* r = sbrk(static_cast<std::intptr_t>(flen));
            if (r == reinterpret_cast<void*>(-1)) return false;
            foreign = B(r);
            fill(foreign, flen, 0x5A);
        }
        EXPECT_GE(brk_now(), U(foreign) + flen) << "break was shrunk below foreign memory";
        EXPECT_TRUE(all_equal(foreign, flen, 0x5A));
        return true;
    }));
}

TEST(brk, private_chunk_that_cannot_be_shrunk_is_wiped) {
    EXPECT_TRUE(child_passes([] {
        constexpr std::size_t n = 400'000;
        std::byte* p;
        {
            bump_allocator a{1u << 20};  // default flags: private
            p = alloc(a, n, 1);
            fill(p, n, 0xEE);
            if (sbrk(4096) == reinterpret_cast<void*>(-1)) return false;  // pin the chunk below the break
        }
        EXPECT_TRUE(all_equal(p, n, 0x00)) << "secret data survived release";
        return true;
    }));
}

TEST(brk, non_private_chunk_that_cannot_be_shrunk_is_madvised_to_zero) {
    // Exercises the madvise fallback in release(): whole pages inside the chunk must read back as zero.
    EXPECT_TRUE(child_passes([] {
        constexpr std::size_t n = 400'000;
        const std::size_t pg = bump::detail::page_size();
        std::byte* p;
        {
            bump_allocator a{1u << 20, flags::RETURN};
            p = alloc(a, n, 1);
            fill(p, n, 0xEE);
            if (sbrk(4096) == reinterpret_cast<void*>(-1)) return false;
        }
        std::byte* pl = bump::detail::align_up(p, pg);
        const std::byte* ph = bump::detail::align_down(p + n, pg);
        EXPECT_LT(pl, ph) << "test region too small for this page size";
        if (pl < ph) EXPECT_TRUE(all_equal(pl, static_cast<std::size_t>(ph - pl), 0x00));
        return true;
    }));
}

TEST(brk, destroying_one_allocator_leaves_an_interleaved_one_intact) {
    EXPECT_TRUE(child_passes([] {
        auto a = std::make_unique<bump_allocator>(2048);
        auto b = std::make_unique<bump_allocator>(2048);
        std::vector<block> b_blocks;
        b_blocks.reserve(128);
        for (int i = 0; i < 50; ++i) {
            (void)get(a->allocate(100, 1));
            std::byte* p = alloc(*b, 100, 1);
            const auto pat = static_cast<unsigned char>(i + 1);
            fill(p, 100, pat);
            b_blocks.push_back({.p = p, .len = 100, .pattern = pat});
        }
        a.reset();  // destroys `a`; its chunks are interleaved with b's
        expect_patterns_intact(b_blocks);
        for (int i = 0; i < 10; ++i) {
            std::byte* p = alloc(*b, 100, 1);
            const auto pat = static_cast<unsigned char>(0xC0 + i);
            fill(p, 100, pat);
            b_blocks.push_back({.p = p, .len = 100, .pattern = pat});
        }
        expect_disjoint(b_blocks);
        expect_patterns_intact(b_blocks);
        b.reset();
        return true;
    }));
}



TEST(stress, random_mixed_sizes_and_alignments) {
    for (const std::size_t chunk : {std::size_t{0}, std::size_t{128}, std::size_t{256}, std::size_t{1024},
                                    std::size_t{4096}, std::size_t{65536}}) {
        const std::uint64_t seed = 0xB0B0 + chunk;
        SCOPED_TRACE(::testing::Message() << "seed " << seed << " chunk " << chunk);
        std::mt19937_64 rng(seed);
        bump_allocator a{chunk};
        std::vector<block> blocks;
        for (int i = 0; i < 3000; ++i) {
            const std::size_t size = rng() % 1500;
            const std::size_t align = std::size_t{1} << (rng() % 9);
            std::byte* p = alloc(a, size, align);
            ASSERT_TRUE(is_aligned(p, align)) << "iter " << i;
            const std::size_t len = size == 0 ? 1 : size;
            const auto pat = static_cast<unsigned char>(i * 13 + 1);
            fill(p, len, pat);
            blocks.push_back({.p = p, .len = len, .pattern = pat});
        }
        expect_disjoint(blocks);
        expect_patterns_intact(blocks);
    }
}

TEST(stress, random_allocate_and_free_last) {
    constexpr std::uint64_t seed = 1234;
    SCOPED_TRACE(::testing::Message() << "seed " << seed);
    std::mt19937_64 rng(seed);
    bump_allocator a{2048};
    std::vector<block> live;
    for (int i = 0; i < 20'000; ++i) {
        if (!live.empty() && rng() % 3 == 0) {
            auto [p, len, pattern] = live.back();
            live.pop_back();
            ASSERT_TRUE(all_equal(p, len, pattern)) << "corrupted before free, iter " << i;
            a.deallocate(p, len);
        } else {
            const std::size_t size = 1 + rng() % 300;
            std::byte* p = alloc(a, size, 1);
            const auto pat = static_cast<unsigned char>(i + 1);
            fill(p, size, pat);
            live.push_back({.p = p, .len = size, .pattern = pat});
        }
    }
    expect_disjoint(live);
    expect_patterns_intact(live);
}

TEST(stress, random_with_periodic_reset) {
    constexpr std::uint64_t seed = 99;
    SCOPED_TRACE(::testing::Message() << "seed " << seed);
    std::mt19937_64 rng(seed);
    adopt_buf<4096> buf;
    bump_allocator a{512};
    ASSERT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
    for (int round = 0; round < 50; ++round) {
        std::vector<block> blocks;
        const int n = static_cast<int>(rng() % 200);
        for (int i = 0; i < n; ++i) {
            const std::size_t size = 1 + rng() % 800;
            std::byte* p = alloc(a, size, std::size_t{1} << (rng() % 7));
            const auto pat = static_cast<unsigned char>(i + round);
            fill(p, size, pat);
            blocks.push_back({.p = p, .len = size, .pattern = pat});
        }
        expect_disjoint(blocks);
        expect_patterns_intact(blocks);
        a.reset();
    }
}


// Each scenario runs in a child with a generous alarm: a deadlock in the allocator or the break
// lock becomes a test failure instead of a hung CI job.

void run_concurrent(const std::size_t chunk_size, const int threads, const int iters, const bool include_large,
                    const bool overaligned) {
    bump_allocator a{chunk_size};
    std::vector<std::vector<block>> per_thread(threads);
    std::atomic<int> alignment_failures{0};
    std::atomic<int> alloc_failures{0};
    for (auto& v : per_thread) v.reserve(iters);

    run_threads(threads, [&](const int t) {
        for (int i = 0; i < iters; ++i) {
            std::size_t size = 1 + (i * 7 + t) % 97;
            if (include_large && i % 50 == 0) size = 2500 + t;
            const std::size_t align = overaligned ? std::size_t{1} << ((i + t) % 8) : 1;
            auto r = a.allocate(size, align);
            if (!r) {
                ++alloc_failures;
                continue;
            }
            auto* p = B(*r);
            if (!is_aligned(p, align)) ++alignment_failures;
            const auto pat = static_cast<unsigned char>(t * 31 + i);
            fill(p, size, pat);
            per_thread[t].push_back({.p = p, .len = size, .pattern = pat});
        }
    });

    EXPECT_EQ(alloc_failures.load(), 0);
    EXPECT_EQ(alignment_failures.load(), 0);
    std::vector<block> all;
    for (auto& v : per_thread) all.insert(all.end(), v.begin(), v.end());
    EXPECT_EQ(all.size(), static_cast<std::size_t>(threads) * iters);
    expect_disjoint(all);
    expect_patterns_intact(all);
}

bool concurrent(const std::size_t chunk, const int threads, const int iters, const bool large, const bool aligned) {
    return child_passes(
        [=] {
            run_concurrent(chunk, threads, iters, large, aligned);
            return true;
        },
        120);
}

TEST(threads, concurrent_local_allocators_are_disjoint) {
    EXPECT_TRUE(child_passes([] {
        bump_allocator a{4096, flags::RETURN};
        constexpr int kThreads = 8;
        constexpr int kIters = 1000;
        std::array<std::vector<block>, kThreads> per;
        for (auto& v : per) v.reserve(kIters);

        run_threads(kThreads, [&](const int t) {
            auto local = a.make_local(512);
            for (int i = 0; i < kIters; ++i) {
                std::byte* p = B(get(local.allocate(24, 8)));
                const auto pattern = static_cast<unsigned char>(t * 17 + i);
                fill(p, 24, pattern);
                per[t].push_back({.p = p, .len = 24, .pattern = pattern});
            }
        });

        std::vector<block> all;
        all.reserve(kThreads * kIters);
        for (auto& v : per) all.insert(all.end(), v.begin(), v.end());
        EXPECT_EQ(all.size(), static_cast<std::size_t>(kThreads * kIters));
        expect_disjoint(all);
        expect_patterns_intact(all);
        return true;
    }, 120));
}

TEST(threads, concurrent_local_and_shared_allocations_are_disjoint) {
    EXPECT_TRUE(child_passes([] {
        bump_allocator a{4096, flags::RETURN};
        constexpr int kThreads = 8;
        constexpr int kIters = 1000;
        std::array<std::vector<block>, kThreads> per;
        for (auto& v : per) v.reserve(kIters);
        std::atomic<int> failures{0};

        run_threads(kThreads, [&](const int t) {
            auto local = a.make_local(512);
            for (int i = 0; i < kIters; ++i) {
                auto r = (t & 1) ? a.allocate(24, 8) : local.allocate(24, 8);
                if (!r) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                const auto pattern = static_cast<unsigned char>(t * 17 + i);
                fill(*r, 24, pattern);
                per[t].push_back({.p = B(*r), .len = 24, .pattern = pattern});
            }
        });

        std::vector<block> all;
        all.reserve(kThreads * kIters);
        for (auto& v : per) all.insert(all.end(), v.begin(), v.end());
        EXPECT_EQ(failures.load(), 0);
        EXPECT_EQ(all.size(), static_cast<std::size_t>(kThreads * kIters));
        expect_disjoint(all);
        expect_patterns_intact(all);
        return true;
    }, 120));
}

TEST(threads, concurrent_small_allocations_default_chunks) {
    EXPECT_TRUE(concurrent(65536, 8, 5000, false, false));
}
TEST(threads, concurrent_small_allocations_tiny_chunks_force_contention) {
    EXPECT_TRUE(concurrent(0, 8, 3000, false, false));
}
TEST(threads, concurrent_small_and_large_allocations) {
    EXPECT_TRUE(concurrent(4096, 8, 3000, true, false));
}
TEST(threads, concurrent_over_aligned_allocations) {
    EXPECT_TRUE(concurrent(4096, 6, 2500, true, true));
}
TEST(threads, two_threads_only) {
    EXPECT_TRUE(concurrent(256, 2, 10000, false, true));
}

TEST(threads, concurrent_create_and_allocate_as) {
    EXPECT_TRUE(child_passes(
        [] {
            bump_allocator a{1024};
            constexpr int kThreads = 6, kIters = 2000;
            std::vector<std::vector<std::pair<int, int>*>> objs(kThreads);
            for (auto& v : objs) v.reserve(kIters);
            run_threads(kThreads, [&](const int t) {
                for (int i = 0; i < kIters; ++i) {
                    if (auto r = a.create<std::pair<int, int>>(t, i)) objs[t].push_back(*r);
                    (void)a.allocate_as<std::uint16_t>(3);
                }
            });
            for (int t = 0; t < kThreads; ++t) {
                EXPECT_EQ(objs[t].size(), static_cast<std::size_t>(kIters));
                for (std::size_t i = 0; i < objs[t].size(); ++i) {
                    if (objs[t][i]->first != t || objs[t][i]->second != static_cast<int>(i)) {
                        ADD_FAILURE() << "object corrupted: thread " << t << " index " << i;
                        return false;
                    }
                }
            }
            return true;
        },
        120));
}

TEST(threads, concurrent_allocators_are_independent) {
    EXPECT_TRUE(child_passes(
        [] {
            constexpr int kThreads = 6;
            std::atomic<int> bad{0};
            run_threads(kThreads, [&](const int t) {
                bump_allocator a{512};
                std::vector<block> blocks;
                blocks.reserve(2000);
                for (int i = 0; i < 2000; ++i) {
                    const std::size_t len = 40 + i % 50;
                    auto r = a.allocate(len, 8);
                    if (!r) {
                        ++bad;
                        return;
                    }
                    const auto pat = static_cast<unsigned char>(t * 40 + i);
                    fill(*r, len, pat);
                    blocks.push_back({.p = B(*r), .len = len, .pattern = pat});
                }
                for (auto& [p, len, pattern] : blocks) {
                    if (!all_equal(p, len, pattern)) {
                        ++bad;
                        return;
                    }
                }
                a.reset();
            });
            EXPECT_EQ(bad.load(), 0);
            return true;
        },
        120));
}

TEST(threads, concurrent_allocator_churn_hammers_the_release_path) {
    // Many short-lived allocators created/destroyed concurrently: all chunks end up interleaved on the
    // one program break, so release() constantly races on the top-of-break check and the shrink.
    EXPECT_TRUE(child_passes(
        [] {
            constexpr int kThreads = 6, kRounds = 400, kBlocks = 40;
            std::atomic<int> bad{0};
            run_threads(kThreads, [&](const int t) {
                for (int round = 0; round < kRounds; ++round) {
                    const flags fl = (round & 1) ? flags::RETURN : (flags::RETURN | flags::PRIVATE);
                    bump_allocator a{static_cast<std::size_t>(256 + (round % 4) * 256), fl};
                    std::array<block, kBlocks> blocks{};
                    for (int i = 0; i < kBlocks; ++i) {
                        const std::size_t len = 1 + static_cast<std::size_t>((i * 13 + t) % 200);
                        auto r = a.allocate(len, 1);
                        if (!r) {
                            ++bad;
                            return;
                        }
                        const auto pat = static_cast<unsigned char>(t * 37 + round + i);
                        fill(*r, len, pat);
                        blocks[i] = {.p = B(*r), .len = len, .pattern = pat};
                    }
                    for (const auto& b : blocks) {
                        if (!all_equal(b.p, b.len, b.pattern)) {
                            ++bad;
                            return;
                        }
                    }
                }  // allocator destroyed here
            });
            EXPECT_EQ(bad.load(), 0);
            return true;
        },
        120));
}

TEST(threads, concurrent_allocation_out_of_adopted_buffer) {
    EXPECT_TRUE(child_passes(
        [] {
            adopt_buf<8192> buf;
            bump_allocator a{512};
            EXPECT_TRUE(a.adopt(buf.b, sizeof buf.b).has_value());
            constexpr int kThreads = 8, kIters = 400;
            std::vector<std::vector<block>> per(kThreads);
            for (auto& v : per) v.reserve(kIters);
            run_threads(kThreads, [&](const int t) {
                for (int i = 0; i < kIters; ++i) {
                    auto r = a.allocate(24, 8);
                    if (!r) continue;
                    const auto pat = static_cast<unsigned char>(t * 17 + i);
                    fill(*r, 24, pat);
                    per[t].push_back({.p = B(*r), .len = 24, .pattern = pat});
                }
            });
            std::vector<block> all;
            for (auto& v : per) all.insert(all.end(), v.begin(), v.end());
            EXPECT_EQ(all.size(), static_cast<std::size_t>(kThreads) * kIters);
            expect_disjoint(all);
            expect_patterns_intact(all);
            return true;
        },
        120));
}

#include <dlfcn.h>

namespace hook {
using sbrk_fn = void* (*)(std::intptr_t);
sbrk_fn real_sbrk() {
    static const auto fn = reinterpret_cast<sbrk_fn>(dlsym(RTLD_NEXT, "sbrk"));
    return fn;
}
std::atomic<std::intptr_t> foreign_bump{0};
std::atomic<int> grow_calls{0};
}  // namespace hook

extern "C" void* sbrk(const std::intptr_t delta) noexcept {
    if (delta > 0) {
        if (const std::intptr_t n = hook::foreign_bump.exchange(0)) hook::real_sbrk()(n);
        hook::grow_calls.fetch_add(1);
    }
    return hook::real_sbrk()(delta);
}

namespace {

using bump::bump_allocator;

std::uintptr_t U(const void* p) { return reinterpret_cast<std::uintptr_t>(p); }
std::uintptr_t brk_now() { return U(sbrk(0)); }
constexpr std::uintptr_t kPad = bump_allocator::chunk_alignment - 1;

std::byte* alloc(bump_allocator& a, const std::size_t size, const std::size_t align) {
    auto r = a.allocate(size, align);
    if (!r) throw std::runtime_error("allocation failed");
    return static_cast<std::byte*>(*r);
}

bool all_equal(const void* p, const std::size_t n, const unsigned char v) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i)
        if (b[i] != v) return false;
    return true;
}

bool child_passes(const std::function<bool()>& fn, const unsigned timeout_s = 10) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        alarm(timeout_s);
        bool ok = false;
        try {
            ok = fn() && !::testing::Test::HasFailure();
        } catch (...) {
        }
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return false;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void align_break() {
    const std::uintptr_t cur = brk_now();
    if (const std::uintptr_t pad = (16 - cur % 16) % 16; pad != 0) hook::real_sbrk()(static_cast<std::intptr_t>(pad));
}

TEST(waste, tail_of_previous_chunk_is_reused_once_the_new_chunk_runs_out) {
    bump_allocator a{1024, bump::flags::RETURN};  // first chunk: 1024 - 32 = 992 bytes capacity
    std::byte* p1 = alloc(a, 480, 1);              // biggest "small" request for this chunk size
    std::byte* p2 = alloc(a, 33, 1);               // chunk A now has 992 - 513 = 479 bytes left
    ASSERT_EQ(p2, p1 + 480);
    const std::byte* tail_lo = p2 + 33;
    const std::byte* tail_hi = p1 + 992;

    const std::byte* p3 = alloc(a, 480, 1);  // 480 > 479: does not fit, a new chunk is created
    ASSERT_TRUE(p3 < p1 || p3 >= tail_hi) << "precondition: the 480-byte block spilled to a new chunk";

    // Keep allocating. The new chunk fills up and further chunks get created, so
    // there are plenty of chances to hand out those 479 bytes.
    std::size_t bytes_from_tail = 0;
    for (int i = 0; i < 2000; ++i) {
        if (const std::byte* p = alloc(a, 64, 1); p >= tail_lo && p < tail_hi) bytes_from_tail += 64;
    }
    // Seven 64-byte blocks fit in 479 bytes. The original allocator hands out none of them:
    // the tail is dead until reset().
    EXPECT_GE(bytes_from_tail, 7u * 64u) << "the 479-byte tail of the first chunk was abandoned";
}

TEST(waste, stranded_bytes_across_many_chunks) {
    // Worst-case pattern for the original: every chunk gets one 480 + one 33, then a 480 that
    // does not fit. Small 16-byte requests in between could have used the leftovers.
    bump_allocator a{1024, bump::flags::RETURN};
    std::size_t requested = 0;
    std::vector<std::pair<std::byte*, std::size_t>> blocks;
    for (int i = 0; i < 200; ++i) {
        for (const std::size_t sz : {std::size_t{480}, std::size_t{33}, std::size_t{16}, std::size_t{16}}) {
            std::byte* p = alloc(a, sz, 1);
            std::memset(p, i & 0xFF, sz);
            blocks.emplace_back(p, sz);
            requested += sz;
        }
    }
    // Sanity: everything still holds its pattern (the fix must not hand out live memory twice).
    for (std::size_t k = 0; k < blocks.size(); ++k) {
        ASSERT_TRUE(all_equal(blocks[k].first, blocks[k].second, static_cast<unsigned char>((k / 4) & 0xFF)))
            << "block " << k << " corrupted";
    }
    SUCCEED() << "requested " << requested << " bytes";
}

TEST(sbrk_race, foreign_break_move_between_sbrk_calls_does_not_leak_regular_chunk) {
    hook::real_sbrk();  // resolve dlsym outside the child's measured window
    EXPECT_TRUE(child_passes([] {
        align_break();
        const std::uintptr_t before = brk_now();
        {
            bump_allocator a{1024, bump::flags::RETURN};
            hook::grow_calls = 0;
            hook::foreign_bump = 1;  // someone else takes 1 byte between our sbrk(0) and sbrk(n)
            std::byte* p = alloc(a, 400, 1);
            std::memset(p, 0x5A, 400);
            EXPECT_EQ(hook::grow_calls.load(), 1)
                << "allocator called sbrk(+n) " << hook::grow_calls.load()
                << " times for ONE chunk: the first region was thrown away";
        }
        // The foreign byte stays (it is not ours). Our chunk must be fully returned.
        const std::uintptr_t after = brk_now();
        EXPECT_LE(after, before + 1 + kPad) << "leaked " << (after - before - 1) << " bytes of program break";
        return true;
    }));
}

TEST(sbrk_race, foreign_break_move_between_sbrk_calls_does_not_leak_large_chunk) {
    hook::real_sbrk();
    EXPECT_TRUE(child_passes([] {
        align_break();
        const std::uintptr_t before = brk_now();
        {
            bump_allocator a{1024, bump::flags::RETURN};
            hook::grow_calls = 0;
            hook::foreign_bump = 1;
            constexpr std::size_t n = 5000;  // large path; 5000 + 32 is not a multiple of 16
            std::byte* p = alloc(a, n, 1);
            std::memset(p, 0x5A, n);  // the whole request must be usable
            EXPECT_TRUE(all_equal(p, n, 0x5A));
            EXPECT_EQ(hook::grow_calls.load(), 1);
        }
        const std::uintptr_t after = brk_now();
        EXPECT_LE(after, before + 1 + kPad) << "leaked " << (after - before - 1) << " bytes of program break";
        return true;
    }));
}

TEST(sbrk_race, chunk_from_a_shifted_region_is_still_usable_up_to_the_large_threshold) {
    hook::real_sbrk();
    EXPECT_TRUE(child_passes([] {
        align_break();
        bump_allocator a{1024, bump::flags::RETURN};
        hook::foreign_bump = 1;
        // 480 + 32 header = 512 = exactly half the chunk: the biggest request that takes the
        // small path. It must fit in the fresh chunk even if that chunk lost up to 15 bytes.
        std::byte* p = alloc(a, 480, 1);
        std::memset(p, 0x11, 480);
        std::byte* q = alloc(a, 480, 1);
        std::memset(q, 0x22, 480);
        EXPECT_TRUE(all_equal(p, 480, 0x11));
        EXPECT_TRUE(all_equal(q, 480, 0x22));
        return true;
    }));
}

}  // namespace

}  // namespace
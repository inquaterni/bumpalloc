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
#ifndef BUMPALLOC_BUMPALLOC_H
#define BUMPALLOC_BUMPALLOC_H
#include <algorithm>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

#include <sys/mman.h>
#include <unistd.h>

namespace bump {
    enum class error: char {
        bad_alignment,
        bad_size,
        out_of_memory,
    };

    template <typename V>
    using result = std::expected<V, error>;

    enum class flags: std::size_t {
        NONE = 0,
        RETURN = 1,
        KEEP = 1 << 1,
        PRIVATE = 1 << 2,
    };

    constexpr auto to_underlying(flags flag) {return static_cast<std::underlying_type_t<flags>>(flag);}
    constexpr flags operator|(const flags a, const flags b) { return static_cast<flags>(to_underlying(a) | to_underlying(b)); }
    constexpr flags operator&(const flags a, const flags b) { return static_cast<flags>(to_underlying(a) & to_underlying(b)); }
    constexpr flags operator^(const flags a, const flags b) { return static_cast<flags>(to_underlying(a) ^ to_underlying(b)); }
    constexpr flags operator~(const flags a) { return static_cast<flags>(~to_underlying(a)); }
    constexpr bool has(const flags v, const flags f) { return (v & f) != flags::NONE; }

    namespace detail {
        inline void* raw_memset(void* p, const int c, const std::size_t n) { return std::memset(p, c, n); }
        inline void secure_zero(void* p, const std::size_t n) {
            if (n == 0) return;
            static constexpr void* (*volatile fn)(void*, int, std::size_t) = &raw_memset;
            fn(p, 0, n);
        }

        constexpr std::size_t page_size() {
            static const auto ps = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
            return ps;
        }

        constexpr std::byte* align_up(std::byte* p, const std::size_t a) {
            return reinterpret_cast<std::byte*>((reinterpret_cast<std::uintptr_t>(p) + a - 1) & ~(static_cast<std::uintptr_t>(a) - 1));
        }
        constexpr std::byte* align_down(std::byte* p, const std::size_t a) {
            return reinterpret_cast<std::byte*>(reinterpret_cast<std::uintptr_t>(p) & ~(static_cast<std::uintptr_t>(a) - 1));
        }
        constexpr bool checked_add(const std::size_t a, const std::size_t b, std::size_t& out) {
#if defined(__GNUC__) || defined(__clang__)
            return !__builtin_add_overflow(a, b, &out);
#else
            if (b > std::numeric_limits<std::size_t>::max() - a) {
                return false;
            }
            out = a + b;
            return true;
#endif
        }

        class spin_lock {
        public:
            constexpr void lock() {
                while (m_flag.test_and_set(std::memory_order_acquire)) {
                    m_flag.wait(true, std::memory_order_relaxed);
                }
            }
            constexpr void unlock() {
                m_flag.clear(std::memory_order_release);
                m_flag.notify_one();
            }
        private:
            std::atomic_flag m_flag{};
        };
        struct guard {
            explicit constexpr guard(spin_lock& l) : m_lock{l} { m_lock.lock(); }
            constexpr ~guard() { m_lock.unlock(); }
            consteval guard(const guard&) = delete;
            consteval guard& operator=(const guard&) = delete;
        private:
            spin_lock& m_lock;
        };


        inline spin_lock g_brk_lock;
    } // namespace detail

    // Heap
    //   8 bytes  8 bytes  8 bytes  8 bytes         cap bytes
    // +--------+--------+--------+--------+---------------------------+
    // |  cap   |  used  | chunk* |  freef |           data            |
    // +--------+--------+--------+--------+---------------------------+
    // ^
    // chunk.this
    template <std::integral T>
    class chunk_base {
    public:
        using word = T;
        using pointer = T*;
        static constexpr std::size_t header_size = 4 * sizeof(word);
        static_assert(sizeof(word) == sizeof(pointer));
        static_assert(sizeof(word) == 4 || sizeof(word) == 8);

        consteval chunk_base() = delete;
        consteval chunk_base(const chunk_base&) = delete;
        consteval chunk_base& operator=(const chunk_base&) = delete;

        static constexpr chunk_base* fill(void* loc, const std::size_t len) {
            auto* c = static_cast<chunk_base*>(loc);
            c->capacity().store(static_cast<word>(len - header_size), std::memory_order_relaxed);
            c->used().store(0, std::memory_order_relaxed);
            c->next().store(nullptr, std::memory_order_relaxed);
            c->free_flags().store(0, std::memory_order_relaxed);
            return c;
        }

        constexpr std::atomic_ref<word> capacity() {
            return ref<word>(0);
        }
        constexpr std::atomic_ref<word> used() {
            return ref<word>(1);
        }
        constexpr std::atomic_ref<chunk_base*> next() {
            return ref<chunk_base*>(2);
        }
        constexpr std::atomic_ref<word> free_flags() {
            return ref<word>(3);
        }
        constexpr std::byte* data() {
            return reinterpret_cast<std::byte*>(this) + header_size;
        }
    private:
        template <typename U>
        constexpr std::atomic_ref<U> ref(const int pos) {
            return std::atomic_ref<U>{*reinterpret_cast<U*>(reinterpret_cast<std::byte*>(this) + pos * sizeof(word))};
        }
    };

    template <std::integral T>
    class bump_allocator_base {
    public:
        using chunk_type = chunk_base<T>;
        using word = chunk_type::word;

        // 4 or 8 bytes so header is 16 byte aligned
        static_assert(sizeof(T) == 4 || sizeof(T) == 8);
        static_assert(std::is_unsigned_v<T>);
        static_assert(sizeof(std::atomic<T>) == sizeof(T));
        // So allocator is freaking fast
        static_assert(std::atomic<T>::is_always_lock_free);
        static_assert(std::atomic<chunk_type*>::is_always_lock_free);

        static constexpr std::size_t chunk_alignment = 16;
        static constexpr std::size_t default_chunk_size = 64 * 1024;
        static constexpr std::size_t default_max_chunk_size = 64 * 1024 * 1024;
        static constexpr std::size_t min_chunk_size = 4 * chunk_type::header_size;
        static constexpr std::size_t max_request = std::numeric_limits<word>::max() / 2;
        static constexpr std::size_t default_local_buffer_size = 512;

        class local_allocator {
        public:
            local_allocator(const local_allocator&) = delete;
            local_allocator& operator=(const local_allocator&) = delete;
            local_allocator(local_allocator&&) = delete;
            local_allocator& operator=(local_allocator&&) = delete;

            [[nodiscard]]
            constexpr result<void*> allocate(std::size_t size, const std::size_t align = alignof(std::max_align_t)) {
                if (!std::has_single_bit(align)) {
                    return std::unexpected{error::bad_alignment};
                }

                if (size == 0) size = 1;
                if (size > max_request) return std::unexpected{error::bad_size};
                if (align > chunk_alignment || size > m_buffer_size) {
                    return m_owner->allocate(size, align);
                }

                if (void* p = try_local(size, align)) return p;

                auto region = m_owner->reserve_local(m_buffer_size, size);
                if (!region) return std::unexpected{region.error()};

                m_begin = region->first;
                m_cur = m_begin;
                m_end = m_begin + region->second;

                if (void* p = try_local(size, align)) return p;
                return std::unexpected{error::out_of_memory};
            }

            template <typename U>
            [[nodiscard]]
            constexpr result<U*> allocate_as(const std::size_t n = 1) {
                if (n > max_request / sizeof(U)) return std::unexpected{error::bad_size};
                auto p = allocate(n * sizeof(U), alignof(U));
                if (!p) return std::unexpected{p.error()};
                return static_cast<U*>(*p);
            }

            template <typename U, typename... Args>
            [[nodiscard]]
            constexpr result<U*> create(Args&&... args) {
                auto p = allocate(sizeof(U), alignof(U));
                if (!p) return std::unexpected{p.error()};
                return new (*p) U(std::forward<Args>(args)...);
            }

            constexpr void deallocate(void* p, std::size_t size) {
                if (p == nullptr) return;
                if (size == 0) size = 1;

                if (has(m_owner->m_chunk_flags, flags::PRIVATE)) {
                    detail::secure_zero(p, size);
                }

                if (m_begin == nullptr) return;
                const auto addr = reinterpret_cast<std::uintptr_t>(p);
                const auto begin = reinterpret_cast<std::uintptr_t>(m_begin);
                const auto end = reinterpret_cast<std::uintptr_t>(m_end);
                if (const auto cur = reinterpret_cast<std::uintptr_t>(m_cur); addr >= begin && addr < end && size <= end - addr && addr + size == cur) {
                    m_cur = static_cast<std::byte*>(p);
                }
            }

            [[nodiscard]]
            constexpr std::size_t buffer_size() const noexcept { return m_buffer_size; }

        private:
            friend class bump_allocator_base;

            explicit constexpr local_allocator(bump_allocator_base& owner, const std::size_t buffer_size)
                : m_owner{&owner}, m_buffer_size{std::min(std::max<std::size_t>(buffer_size, 1),
                owner.m_chunk_size - chunk_type::header_size)} {}

            constexpr void* try_local(const std::size_t size, const std::size_t align) {
                if (m_cur == nullptr) return nullptr;

                const auto addr = reinterpret_cast<std::uintptr_t>(m_cur);
                const auto aligned = (addr + (align - 1)) & ~(static_cast<std::uintptr_t>(align) - 1);
                if (const auto end = reinterpret_cast<std::uintptr_t>(m_end); aligned > end || size > end - aligned) return nullptr;

                auto* p = reinterpret_cast<std::byte*>(aligned);
                m_cur = p + size;
                return p;
            }

            bump_allocator_base* m_owner;
            const std::size_t m_buffer_size;
            std::byte* m_begin = nullptr;
            std::byte* m_cur = nullptr;
            std::byte* m_end = nullptr;
        };

        [[nodiscard]]
        constexpr local_allocator make_local(const std::size_t buffer_size = default_local_buffer_size) {
            return local_allocator{*this, buffer_size};
        }

        explicit constexpr bump_allocator_base(const std::size_t chunk_size = default_chunk_size,
                                     const flags chunk_flags = flags::RETURN | flags::PRIVATE,
                                     const std::size_t max_chunk_size = default_max_chunk_size)
            : m_chunk_size{clamp_chunk(chunk_size)},
              m_max_chunk_size{std::max(m_chunk_size, clamp_chunk(max_chunk_size))},
              m_next_size{m_chunk_size},
              m_chunk_flags{chunk_flags} {}

        consteval bump_allocator_base(const bump_allocator_base&) = delete;
        consteval bump_allocator_base& operator=(const bump_allocator_base&) = delete;

        constexpr ~bump_allocator_base() {
            drain(m_head.exchange(nullptr, std::memory_order_acquire),
                  m_large.exchange(nullptr, std::memory_order_acquire), false);
        }

        [[nodiscard]]
        constexpr result<void*> allocate(std::size_t size, const std::size_t align = alignof(std::max_align_t)) {
            if (!std::has_single_bit(align)) {
                return std::unexpected{error::bad_alignment};
            }

            if (size == 0) size = 1;
            const std::size_t extra = align > chunk_alignment ? align - 1 : 0;
            if (size > max_request || extra > max_request) return std::unexpected{error::bad_size};

            std::size_t need = 0;
            if (!detail::checked_add(chunk_type::header_size, extra, need) ||
                !detail::checked_add(need, size, need)) {
                return std::unexpected{error::bad_size};
            }
            if (need > m_chunk_size / 2) {
                return allocate_large(size, align, need);
            }

            if (chunk_type* head = m_head.load(std::memory_order_acquire)) {
                if (void* p = try_bump(head, size, align)) return p;
            }

            detail::guard g{m_grow_lock};
            chunk_type* head = m_head.load(std::memory_order_acquire);
            if (head != nullptr) {
                if (void* p = try_bump(head, size, align)) return p;
                for (chunk_type* c = head->next().load(std::memory_order_relaxed);
                     c != nullptr;
                     c = c->next().load(std::memory_order_relaxed)) {
                    if (void* p = try_bump(c, size, align)) return p;
                }
            }

            const std::size_t sz = m_next_size.load(std::memory_order_relaxed);
            auto fresh = new_chunk(sz, m_chunk_flags);
            if (!fresh) return std::unexpected{fresh.error()};

            m_next_size.store(std::min(sz * 2, m_max_chunk_size), std::memory_order_relaxed);

            void* p = try_bump(*fresh, size, align);
            (*fresh)->next().store(head, std::memory_order_relaxed);
            m_head.store(*fresh, std::memory_order_release);
            return p;
        }

        template <typename U>
        [[nodiscard]]
        constexpr result<U*> allocate_as(const std::size_t n = 1) {
            if (n > max_request / sizeof(U)) return std::unexpected{error::bad_size};
            auto p = allocate(n * sizeof(U), alignof(U));
            if (!p) return std::unexpected{p.error()};
            return static_cast<U*>(*p);
        }

        template <typename U, typename... Args>
        [[nodiscard]]
        constexpr result<U*> create(Args&&... args) {
            auto p = allocate(sizeof(U), alignof(U));
            if (!p) {
                return std::unexpected{p.error()};
            }
            return new (*p) U(std::forward<Args>(args)...);
        }

        constexpr void deallocate(void* p, std::size_t size) {
            if (p == nullptr) return;
            if (size == 0) size = 1;
            if (has(m_chunk_flags, flags::PRIVATE)) {
                detail::secure_zero(p, size);
            }

            chunk_type* c = m_head.load(std::memory_order_acquire);

            if (c == nullptr) return;

            auto* base = c->data();
            auto* bp = static_cast<std::byte*>(p);
            const std::size_t cap = c->capacity().load(std::memory_order_relaxed);

            if (bp < base || bp >= base + cap) return;

            const auto off = static_cast<word>(bp - base);
            word expected = static_cast<word>(off + size);
            c->used().compare_exchange_strong(expected, off, std::memory_order_relaxed);
        }

        constexpr result<void> adopt(void* buf, std::size_t len, flags f = flags::KEEP) {
            if (buf == nullptr || len <= chunk_type::header_size) {
                return std::unexpected{error::bad_size};
            }
            if (reinterpret_cast<std::uintptr_t>(buf) % chunk_alignment != 0) {
                return std::unexpected{error::bad_alignment};
            }
            if (len - chunk_type::header_size > max_request) {
                return std::unexpected{error::bad_size};
            }

            chunk_type* c = chunk_type::fill(buf, len);
            f = (f & ~flags::RETURN) | (m_chunk_flags & flags::PRIVATE);

            c->free_flags().store(static_cast<word>(to_underlying(f)), std::memory_order_relaxed);
            detail::guard g{m_grow_lock};
            c->next().store(m_head.load(std::memory_order_relaxed), std::memory_order_relaxed);
            m_head.store(c, std::memory_order_release);
            return {};
        }

        // NOT thread-safe: no concurrent allocate()/deallocate(), and no active
        // local_allocator handles. Invalidates every pointer handed out so far.
        constexpr void reset() {
            chunk_type* kept = drain(m_head.exchange(nullptr, std::memory_order_acquire),
                                     m_large.exchange(nullptr, std::memory_order_acquire), true);
            m_head.store(kept, std::memory_order_release);
        }

    private:
        std::atomic<chunk_type*> m_head{nullptr};
        std::atomic<chunk_type*> m_large{nullptr};
        const std::size_t m_chunk_size;
        const std::size_t m_max_chunk_size;
        std::atomic<std::size_t> m_next_size;
        const flags m_chunk_flags;
        detail::spin_lock m_grow_lock;

        static constexpr std::size_t clamp_chunk(const std::size_t n) {
            return std::clamp(n, min_chunk_size, max_request);
        }

        static constexpr word chunk_flag_mask = static_cast<word>(
            to_underlying(flags::RETURN) |
            to_underlying(flags::KEEP) |
            to_underlying(flags::PRIVATE)
        );
        static constexpr unsigned chunk_pad_shift = std::bit_width(chunk_flag_mask);
        static constexpr word chunk_pad_mask =
            static_cast<word>(chunk_alignment - 1) << chunk_pad_shift;

        static constexpr word pack_chunk_flags(const flags f, const std::size_t pad = 0) {
            return (static_cast<word>(to_underlying(f)) & chunk_flag_mask) |
                   (static_cast<word>(pad) << chunk_pad_shift);
        }

        static constexpr flags chunk_flags_of(chunk_type* c) {
            return static_cast<flags>(
                c->free_flags().load(std::memory_order_relaxed) & chunk_flag_mask
            );
        }

        static constexpr std::size_t chunk_pad_of(chunk_type* c) {
            return static_cast<std::size_t>(
                (c->free_flags().load(std::memory_order_relaxed) & chunk_pad_mask)
                >> chunk_pad_shift
            );
        }

        static constexpr bool try_reserve_local(chunk_type* c,
                                                const std::size_t preferred,
                                                const std::size_t minimum,
                                                std::byte*& out,
                                                std::size_t& out_size) {
            constexpr std::size_t mask = chunk_alignment - 1;
            const std::size_t cap = c->capacity().load(std::memory_order_relaxed);
            auto used = c->used();
            std::size_t cur = used.load(std::memory_order_relaxed);

            while (true) {
                if (cur > cap) return false;
                const std::size_t pad = (chunk_alignment - (cur & mask)) & mask;
                if (pad > cap - cur) return false;

                const std::size_t start = cur + pad;
                const std::size_t available = cap - start;
                if (available < minimum) return false;

                const std::size_t amount = std::min(preferred, available);
                const word next = static_cast<word>(start + amount);
                word expected = static_cast<word>(cur);
                if (used.compare_exchange_weak(expected, next, std::memory_order_relaxed)) {
                    out = c->data() + start;
                    out_size = amount;
                    return true;
                }
                cur = expected;
            }
        }

        constexpr result<std::pair<std::byte*, std::size_t>> reserve_local(const std::size_t preferred,
                                                                 const std::size_t minimum) {
            std::byte* begin = nullptr;
            std::size_t amount = 0;

            if (chunk_type* head = m_head.load(std::memory_order_acquire)) {
                if (try_reserve_local(head, preferred, minimum, begin, amount)) {
                    return std::pair{begin, amount};
                }
            }

            detail::guard g{m_grow_lock};
            chunk_type* head = m_head.load(std::memory_order_acquire);
            if (head != nullptr) {
                if (try_reserve_local(head, preferred, minimum, begin, amount)) {
                    return std::pair{begin, amount};
                }

                for (chunk_type* c = head->next().load(std::memory_order_relaxed);
                     c != nullptr;
                     c = c->next().load(std::memory_order_relaxed)) {
                    if (try_reserve_local(c, preferred, minimum, begin, amount)) {
                        return std::pair{begin, amount};
                    }
                }
            }

            const std::size_t sz = m_next_size.load(std::memory_order_relaxed);
            auto fresh = new_chunk(sz, m_chunk_flags);
            if (!fresh) return std::unexpected{fresh.error()};

            if (!try_reserve_local(*fresh, preferred, minimum, begin, amount)) {
                release(*fresh);
                return std::unexpected{error::out_of_memory};
            }

            m_next_size.store(std::min(sz * 2, m_max_chunk_size), std::memory_order_relaxed);
            (*fresh)->next().store(head, std::memory_order_relaxed);
            m_head.store(*fresh, std::memory_order_release);
            return std::pair{begin, amount};
        }

        static constexpr void* try_bump(chunk_type* c, const std::size_t size, const std::size_t align) {
            auto used = c->used();
            const std::size_t cap = c->capacity().load(std::memory_order_relaxed);
            std::byte* base = c->data();
            std::size_t cur = used.load(std::memory_order_relaxed);
            while (true) {
                const auto addr = reinterpret_cast<std::uintptr_t>(base) + cur;
                const std::size_t pad = ((addr + (align - 1)) & ~(static_cast<std::uintptr_t>(align) - 1)) - addr;
                if (pad > cap - cur || size > cap - cur - pad) return nullptr;

                const auto next = static_cast<word>(cur + pad + size);
                word expected = static_cast<word>(cur);
                if (used.compare_exchange_weak(expected, next, std::memory_order_relaxed)) {
                    return base + cur + pad;
                }
                cur = expected;
            }
        }

        constexpr result<void*> allocate_large(const std::size_t size, const std::size_t align, const std::size_t need) {
            auto c = new_chunk(need, m_chunk_flags & ~flags::KEEP);
            if (!c) return std::unexpected{c.error()};

            void* p = try_bump(*c, size, align);
            chunk_type* old = m_large.load(std::memory_order_relaxed);
            do {
                (*c)->next().store(old, std::memory_order_relaxed);
            } while (!m_large.compare_exchange_weak(old, *c, std::memory_order_release,
                                                   std::memory_order_relaxed));
            return p;
        }

        static constexpr result<chunk_type*> new_chunk(const std::size_t len, const flags f) {
            constexpr std::size_t mask = chunk_alignment - 1;
            if (len > static_cast<std::size_t>(std::numeric_limits<std::intptr_t>::max()) / 2) {
                return std::unexpected{error::bad_size};
            }
            const std::size_t len16 = (len + mask) & ~mask;
            const std::size_t extent = len16 + mask;

            void* r;
            {
                detail::guard g{detail::g_brk_lock};
                r = sbrk(static_cast<std::intptr_t>(extent));
            }

            if (r == reinterpret_cast<void*>(-1)) {
                return std::unexpected{error::out_of_memory};
            }

            const auto raw = reinterpret_cast<std::uintptr_t>(r);
            const auto aligned = (raw + mask) & ~static_cast<std::uintptr_t>(mask);
            const auto pad = aligned - raw;

            chunk_type* c = chunk_type::fill(
                reinterpret_cast<void*>(aligned),
                len16
            );

            c->free_flags().store(
                pack_chunk_flags(f, pad),
                std::memory_order_relaxed
            );

            return c;
        }


        static constexpr void wipe_used(chunk_type* c, const bool pages) {
            std::byte* lo = c->data();
            std::byte* hi = lo + c->used().load(std::memory_order_relaxed);
            if (lo == hi) return;
            if (pages) {
                const std::size_t pg = detail::page_size();
                std::byte* pl = detail::align_up(lo, pg);
                if (std::byte* ph = detail::align_down(hi, pg); pl < ph) {
                    if (madvise(pl, static_cast<std::size_t>(ph - pl), MADV_DONTNEED) != 0)
                        detail::secure_zero(pl, static_cast<std::size_t>(ph - pl));
                    detail::secure_zero(lo, static_cast<std::size_t>(pl - lo));
                    detail::secure_zero(ph, static_cast<std::size_t>(hi - ph));
                    return;
                }
            }
            detail::secure_zero(lo, static_cast<std::size_t>(hi - lo));
        }

        static constexpr void release(chunk_type* c) {
            const flags f = chunk_flags_of(c);
            if (!has(f, flags::RETURN)) return;
            if (has(f, flags::PRIVATE)) wipe_used(c, true);

            auto* base = reinterpret_cast<std::byte*>(c);
            const std::size_t len =
                chunk_type::header_size + c->capacity().load(std::memory_order_relaxed);

            const std::size_t pad = chunk_pad_of(c);
            const std::size_t extent = len + chunk_alignment - 1;

            auto* raw = base - pad;
            auto* end = raw + extent;

            {
                detail::guard g{detail::g_brk_lock};
                if (sbrk(0) == end &&
                    sbrk(-static_cast<std::intptr_t>(extent)) != reinterpret_cast<void*>(-1)) {
                    return;
                    }
            }

            if (!has(f, flags::PRIVATE)) {
                const std::size_t pg = detail::page_size();
                std::byte* pl = detail::align_up(raw, pg);

                if (const std::byte* ph = detail::align_down(end, pg); pl < ph) {
                    madvise(pl, static_cast<std::size_t>(ph - pl), MADV_DONTNEED);
                }
            }
        }

        static constexpr chunk_type* drain(chunk_type* a, chunk_type* b, const bool keep) {
            chunk_type* kept_head = nullptr;
            chunk_type* kept_tail = nullptr;
            while (a != nullptr || b != nullptr) {
                const bool take_a = b == nullptr ||
                    (a != nullptr && reinterpret_cast<std::uintptr_t>(a) > reinterpret_cast<std::uintptr_t>(b));
                chunk_type*& src = take_a ? a : b;
                chunk_type* c = src;
                src = c->next().load(std::memory_order_relaxed);
                if (const flags f = chunk_flags_of(c); keep && has(f, flags::KEEP)) {
                    if (has(f, flags::PRIVATE)) wipe_used(c, false);

                    c->used().store(0, std::memory_order_relaxed);
                    c->next().store(nullptr, std::memory_order_relaxed);

                    if (kept_tail != nullptr) {
                        kept_tail->next().store(c, std::memory_order_relaxed);
                    }
                    else kept_head = c;
                    kept_tail = c;
                } else {
                    release(c);
                }
            }
            return kept_head;
        }
    };

    using chunk = chunk_base<std::size_t>;
    using bump_allocator = bump_allocator_base<std::size_t>;
    static_assert(std::atomic_ref<chunk::word>::is_always_lock_free);
    static_assert(std::atomic_ref<chunk*>::is_always_lock_free);
    static_assert(std::atomic_ref<chunk::word>::required_alignment <= sizeof(chunk::word));
} // namespace bump

#endif //BUMPALLOC_BUMPALLOC_H
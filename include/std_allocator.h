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
#ifndef BUMPALLOC_STD_ALLOCATOR_H
#define BUMPALLOC_STD_ALLOCATOR_H
#include "bumpalloc.h"

namespace bump {
    template <typename T>
    class std_allocator {
        template <typename>
        friend class std_allocator;

    public:
        using value_type = T;
        using size_type = std::size_t;
        using difference_type = std::ptrdiff_t;

        using propagate_on_container_move_assignment = std::true_type;
        using propagate_on_container_swap = std::true_type;
        using is_always_equal = std::false_type;

        template <typename U>
        struct rebind {
            using other = std_allocator<U>;
        };

        constexpr std_allocator() noexcept = default;

        explicit constexpr std_allocator(bump_allocator& resource) noexcept
            : m_resource{&resource} {}

        template <typename U>
        explicit constexpr std_allocator(const std_allocator<U>& other) noexcept
            : m_resource{other.m_resource} {}

        [[nodiscard]]
        T* allocate(const size_type n) {
            if (m_resource == nullptr)
                throw std::bad_alloc{};

            if (n > max_size())
                throw std::bad_array_new_length{};

            auto p = m_resource->allocate(n * sizeof(T), alignof(T));

            if (!p)
                throw std::bad_alloc{};

            return static_cast<T*>(*p);
        }

        constexpr void deallocate(T* p, const size_type n) noexcept {
            if (m_resource != nullptr)
                m_resource->deallocate(p, n * sizeof(T));
        }

        [[nodiscard]]
        // ReSharper disable once CppMemberFunctionMayBeStatic
        constexpr size_type max_size() const noexcept {
            return bump_allocator::max_request / sizeof(T);
        }

        template <typename U>
        [[nodiscard]]
        constexpr bool operator==(const std_allocator<U>& other) const noexcept {
            return m_resource == other.m_resource;
        }

    private:
        bump_allocator* m_resource = nullptr;
    };
}

#endif // BUMPALLOC_STD_ALLOCATOR_H

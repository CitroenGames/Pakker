#pragma once
#include <memory>
#include <limits>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// Optional caller-supplied allocation policy for PakReader's long-lived
// bookkeeping (file table, lookup slots, names, snapshot, mapping guard, path
// and key strings). Pakker only routes allocations through it; the policy owns
// the storage, its accounting and the order in which it is freed. Every
// allocation keeps the policy alive through PakIssuedAllocator::policy.
// mark_incomplete() tells the policy the reader also holds memory it does not
// see (stream fallback, decoded caches). Without a policy PakIssuedAllocator
// is std::allocator.
class PakIssuedAllocationPolicy
{
public:
    virtual ~PakIssuedAllocationPolicy() = default;
    virtual void* allocate_original(std::size_t, std::size_t) = 0;
    virtual void free_original(void*, std::size_t, std::size_t) noexcept = 0;
    virtual void mark_incomplete() noexcept = 0;
};

template<class T> class PakIssuedAllocator
{
public:
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_copy_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    using is_always_equal = std::false_type;
    std::shared_ptr<PakIssuedAllocationPolicy> policy;
    PakIssuedAllocator() noexcept = default;
    explicit PakIssuedAllocator(std::shared_ptr<PakIssuedAllocationPolicy> actual) noexcept
        : policy(std::move(actual)) {}
    template<class U> PakIssuedAllocator(const PakIssuedAllocator<U>& other) noexcept
        : policy(other.policy) {}
    T* allocate(std::size_t n)
    {
        if (n > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) throw std::bad_alloc();
        if (!policy) return std::allocator<T>{}.allocate(n);
        return static_cast<T*>(policy->allocate_original(n * sizeof(T), alignof(T)));
    }
    void deallocate(T* p, std::size_t n) noexcept
    {
        if (!policy) { std::allocator<T>{}.deallocate(p, n); return; }
        policy->free_original(p, n * sizeof(T), alignof(T));
    }
    template<class U> bool operator==(const PakIssuedAllocator<U>& other) const noexcept
    {
        return policy.get() == other.policy.get() &&
            !policy.owner_before(other.policy) && !other.policy.owner_before(policy);
    }
};
template<class T> using PakIssuedVector = std::vector<T, PakIssuedAllocator<T>>;
using PakIssuedString = std::basic_string<char, std::char_traits<char>, PakIssuedAllocator<char>>;

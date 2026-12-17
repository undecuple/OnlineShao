#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>

namespace openshao {
// std::atomic<std::shared_ptr<T>> where the standard library has it, else a mutex-guarded stand-in with the same calls
// (load, store, compare_exchange_strong). libc++ (llvm-mingw's, used for the Windows release package) has no
// std::atomic<std::shared_ptr<T>>; MSVC's and libstdc++'s do. The memory_order arguments are accepted and the mutex
// gives at least the ordering they ask for.
#if defined(__cpp_lib_atomic_shared_ptr) && __cpp_lib_atomic_shared_ptr >= 201711L
template <class T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;
#else
template <class T>
class AtomicSharedPtr {
public:
    AtomicSharedPtr() = default;
    AtomicSharedPtr(std::shared_ptr<T> value) : value_(std::move(value)) {}
    AtomicSharedPtr(const AtomicSharedPtr&) = delete;
    AtomicSharedPtr& operator=(const AtomicSharedPtr&) = delete;

    std::shared_ptr<T> load(std::memory_order = std::memory_order_seq_cst) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return value_;
    }
    void store(std::shared_ptr<T> value, std::memory_order = std::memory_order_seq_cst) {
        std::shared_ptr<T> old;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            old = std::exchange(value_, std::move(value));
        }
        // old is released here, outside the lock: its destructor may take time or take other locks.
    }
    bool compare_exchange_strong(std::shared_ptr<T>& expected, std::shared_ptr<T> desired,
                                 std::memory_order = std::memory_order_seq_cst) {
        std::shared_ptr<T> old;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (value_ == expected) {
                old = std::exchange(value_, std::move(desired));
                return true;
            }
            expected = value_;
        }
        return false;
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<T> value_;
};
#endif
}  // namespace openshao

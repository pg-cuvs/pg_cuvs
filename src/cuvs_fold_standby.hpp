#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>

/* Only a never-exposed buffer belongs here. Taking it transfers exclusive
 * ownership; a current, retired, or published owner cannot be reclaimed
 * through this slot, or return a stale ticket into it. */
template <typename Buffer>
class CuvsFoldStandby
{
public:
    std::unique_ptr<Buffer> take(std::size_t minimum)
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (!idle_ || idle_->capacity < minimum)
            return nullptr;
        return std::move(idle_);
    }

    template <typename Allocate>
    void prime(std::size_t minimum, Allocate&& allocate)
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (idle_ && idle_->capacity >= minimum)
            return;
        /* The allocator must be the producer path, and destruction must not
         * enter the standby. Foreground must never observe staged storage
         * charged but still unavailable for reclaim. */
        idle_.reset();
        idle_ = allocate();
    }

    std::size_t bytes() const
    {
        std::lock_guard<std::mutex> guard(lock_);
        return idle_ ? idle_->capacity : 0;
    }

    /* Have the allocator first try existing backing. Recover ordinary
     * foreground semantics by returning idle storage before retry. */
    template <typename OutOfMemory, typename TryExisting, typename Allocate, typename Reclaimed>
    auto foreground(TryExisting&& existing, Allocate&& allocate, Reclaimed&& reclaimed)
    {
        auto release_idle = [&] {
            const auto bytes = idle_->capacity;
            idle_.reset();
            reclaimed(bytes);
        };
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (idle_)
            {
                try { return existing(); }
                catch (const OutOfMemory&) { release_idle(); }
            }
        }
        /* Pool growth may enter the driver. Keep the standby slot available
         * to registry callers during that allocation. A new standby may
         * have appeared while the lock was dropped. */
        try { return allocate(); }
        catch (const OutOfMemory&)
        {
            std::lock_guard<std::mutex> guard(lock_);
            if (!idle_)
                throw;
            release_idle();
        }
        return allocate();
    }

    /* The usage counter must be sampled while the standby cannot change
     * owners; a reclaim in progress is conservatively still charged. */
    template <typename Live>
    std::size_t charged(std::size_t sampled, Live&& live) const
    {
        std::lock_guard<std::mutex> guard(lock_);
        if (!idle_)
            return sampled;
        const auto used = std::max(sampled, static_cast<std::size_t>(live()));
        return idle_->capacity <= used ? used - idle_->capacity : used;
    }

private:
    mutable std::mutex lock_;
    std::unique_ptr<Buffer> idle_;
};

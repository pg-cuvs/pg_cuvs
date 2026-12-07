#pragma once

#include <cstdint>
#include <mutex>

/* The registry serializes publication, but destruction can run concurrently
 * with a new producer. Only an unexposed ticket can make its range reusable. */
class CuvsFoldPrefix
{
public:
    CuvsFoldPrefix(uint64_t initial, uint64_t capacity)
        : published_(initial), capacity_(capacity) {}

    uint64_t capacity() const { return capacity_; }

    bool available(uint64_t from, uint64_t to) const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return !pending_ && fits(from, to);
    }

    uint64_t begin(uint64_t from, uint64_t to)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (pending_ || !fits(from, to) || next_ == UINT64_MAX)
            return 0;
        pending_ = ++next_;
        end_ = to;
        return pending_;
    }

    bool expose(uint64_t ticket)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!ticket || pending_ != ticket)
            return false;
        published_ = end_;
        pending_ = 0;
        return true;
    }

    void abandon(uint64_t ticket)
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (pending_ == ticket)
            pending_ = 0;
    }

private:
    bool fits(uint64_t from, uint64_t to) const
    {
        return from == published_ && from < to && to <= capacity_;
    }

    mutable std::mutex mutex_;
    uint64_t published_;
    const uint64_t capacity_;
    uint64_t end_ = 0;
    uint64_t next_ = 0;
    uint64_t pending_ = 0;
};

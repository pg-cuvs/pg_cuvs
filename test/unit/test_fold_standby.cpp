#include "cuvs_fold_standby.hpp"
#include <cassert>
#include <memory>
#include <future>
#include <chrono>

struct Buffer
{
    Buffer(std::size_t bytes, unsigned& releases)
        : capacity(bytes), releases(releases) {}
    ~Buffer() { ++releases; }
    std::size_t capacity;
    unsigned& releases;
};

int main()
{
    CuvsFoldStandby<Buffer> standby;
    unsigned releases = 0;
    auto prime = [&](std::size_t bytes) {
        standby.prime(bytes,[&] { return std::make_unique<Buffer>(bytes, releases); });
    };
    prime(128);
    assert(standby.charged(256, [] { return 256u; }) == 128);
    assert(!standby.take(129));
    auto current = standby.take(120);
    assert(current && standby.charged(256, [] { assert(false); return 0u; }) == 256);
    assert(!standby.take(0));
    prime(256);
    prime(64);
    assert(releases == 0);
    current.reset(); /* A late release does not affect the new generation. */
    assert(releases == 1 && standby.bytes() == 256);
    auto foreground = standby.take(0);
    assert(foreground && !standby.bytes());
    assert(!standby.take(1)); /* Fold must defer when offered credit was reclaimed. */
    foreground.reset();
    assert(releases == 2);
    prime(4096);
    std::size_t reclaimed = 0;
    auto record = [&](std::size_t bytes) { reclaimed += bytes; };
    auto result = standby.foreground<std::bad_alloc>(
        []() -> int { throw std::bad_alloc(); },
        [&] {
            assert(releases == 3);
            return 77;
        }, record);
    assert(result == 77 && reclaimed == 4096);
    prime(4096);
    result = standby.foreground<std::bad_alloc>(
        [] { return 13; }, [] { assert(false); return 0; }, record);
    assert(result == 13 && releases == 3 && standby.bytes() == 4096);
    std::promise<void> entered, resume;
    auto reader = std::async(std::launch::async, [&] {
        return standby.foreground<std::bad_alloc>([&]() -> int {
            entered.set_value();
            resume.get_future().wait();
            throw std::bad_alloc();
        }, [] { return 19; }, record);
    });
    entered.get_future().wait();
    auto fold = std::async(std::launch::async,[&] { return standby.take(0); });
    assert(fold.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    resume.set_value();
    assert(reader.get() == 19 && !fold.get() && releases == 4 && reclaimed == 8192);

    unsigned attempts = 0;
    result = standby.foreground<std::bad_alloc>(
        [] { assert(false); return 0; },
        [&] {
            assert(!standby.bytes());
            if (++attempts == 1)
            {
                prime(128);
                throw std::bad_alloc();
            }
            return 23;
        }, record);
    assert(result == 23 && attempts == 2 && releases == 5 && reclaimed == 8320);
}

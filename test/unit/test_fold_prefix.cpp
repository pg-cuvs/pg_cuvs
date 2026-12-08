#include "cuvs_fold_prefix.hpp"
#include "cuvs_fold_prefix_charge.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <memory>

int main()
{
    CuvsFoldPrefix prefix(4, 8);
    std::array<int,8> storage{10,20,30,40};
    const auto old = storage;
    auto first = prefix.begin(4, 6);
    assert(first && !prefix.begin(4, 7));
    storage[4] = 50;
    storage[5] = 60;
    prefix.abandon(first);
    auto retry = prefix.begin(4, 6);
    assert(retry && retry != first && !prefix.expose(first));
    prefix.abandon(first);
    assert(prefix.expose(retry));
    assert(!prefix.begin(4, 7));  // READY may already have a reader.
    assert(!prefix.begin(6, 9));  // No write beyond actual capacity.
    auto delayed = prefix.begin(6, 8);
    assert(delayed && prefix.expose(delayed));
    storage[6] = 70;
    storage[7] = 80;
    assert(std::equal(storage.begin(),storage.begin()+4,old.begin()));
    assert(!prefix.begin(6,8));
    assert(!prefix.expose(retry));
    CuvsFoldPrefixCharge charge{32768,3};
    assert(!cuvs_fold_prefix_charge_drop(&charge));
    assert(!cuvs_fold_prefix_charge_drop(&charge));
    assert(cuvs_fold_prefix_charge_drop(&charge));
    assert(charge.capacity == 32768);
}

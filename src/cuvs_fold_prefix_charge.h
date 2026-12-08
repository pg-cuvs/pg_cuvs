#ifndef CUVS_FOLD_PREFIX_CHARGE_H
#define CUVS_FOLD_PREFIX_CHARGE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct CuvsFoldPrefixCharge {
    size_t capacity;
    size_t owners;
} CuvsFoldPrefixCharge;

/* Registry lock only; the final caller releases the charge after its graph
 * destructor confirms the storage can return to RMM. */
static inline bool
cuvs_fold_prefix_charge_drop(CuvsFoldPrefixCharge *charge)
{
    return --charge->owners == 0;
}

#endif

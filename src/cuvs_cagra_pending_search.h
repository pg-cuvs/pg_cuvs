#ifndef CUVS_CAGRA_PENDING_SEARCH_H
#define CUVS_CAGRA_PENDING_SEARCH_H

#ifdef CUVS_PAGE_FORMAT
#include "cuvs_cagra_pages.h"
#include "cuvs_ipc.h"
#include "utils/snapshot.h"

bool cuvs_cagra_local_supplement(Relation index, Relation heap, Snapshot snapshot,
                                 const CuvsCagraMeta *meta, BlockNumber blocks,
                                 uint64 from, uint64 upto, CuvsPageSupplement *supplement);
bool cuvs_cagra_filtered_supplement(Relation index, Relation heap, Snapshot snapshot,
                                    const CuvsCagraMeta *meta, BlockNumber blocks,
                                    uint64 from, uint64 upto, CuvsPageSupplement *supplement,
                                    uint64 *visible_tids);
bool cuvs_cagra_resident_supplement(Relation index, Relation heap, Snapshot snapshot,
                                    const CuvsCagraMeta *meta, BlockNumber blocks, uint64 from,
                                    uint64 upto, CuvsPageSupplement *supplement);
#ifdef CUVS_CAGRA_FOLD_ENABLED
#include "storage/fd.h"
bool cuvs_cagra_spool_recovery(Relation index, Relation heap, const CuvsCagraMeta *meta,
                               uint64 from, File file, uint32 *placeholder_rows, uint32 *physical_dead_slots);
bool cuvs_cagra_fold_supplement(Relation index, Relation heap, Snapshot snapshot,
                                const CuvsCagraMeta *meta, BlockNumber blocks,
                                uint64 from, uint64 upto, CuvsPageSupplement *supplement);
#endif
void cuvs_cagra_free_supplement(CuvsPageSupplement *supplement);
#endif

#endif

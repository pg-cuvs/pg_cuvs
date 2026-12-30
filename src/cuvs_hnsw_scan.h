#ifndef CUVS_HNSW_SCAN_H
#define CUVS_HNSW_SCAN_H

#include "access/amapi.h"
#include "utils/rel.h"

/* Explicit exact mode is off by default; automatic cover publication and
 * selective ANN/repair union have separate storage/maintenance contracts. */
void cuvs_hnsw_scan_init(void);
bool cuvs_hnsw_scan_exact_requested(void);
void cuvs_hnsw_scan_wrap(IndexAmRoutine *routine);
extern const IndexAmRoutine *cuvs_hnsw_scan_delegate(void);

/* Pin pgvector's hnsw.iterative_scan to "off" for an internal pg_cuvs scan
 * without altering the caller's session setting. Returns the GUC nest level
 * to pass to cuvs_hnsw_iterative_scan_restore(), or 0 if no override was needed. */
int cuvs_hnsw_iterative_scan_pin_off(void);
void cuvs_hnsw_iterative_scan_restore(int nestlevel);

/* True when a scan of this index is answered by the exact module (the merge of a CERTIFIED index, or of a LOST one that a VACUUM took
 * off while cover_vacuum_merge() in cuvs_hnsw_scan.c allows it; the whole heap of any other LOST or untrusted one) and not by the graph alone
 * (a CERTIFIED index whose ledger holds no key is the exception: its scan is pgvector's own, and planning still treats it as served). Decided from the descriptor class, which does not change between planning and
 * scanning except between CERTIFIED and LOST: an OFF or LEGACY index stays so until it is built again. */
bool cuvs_hnsw_scan_exact_served(Relation index);

#endif

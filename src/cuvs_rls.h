#ifndef CUVS_RLS_H
#define CUVS_RLS_H

#include "postgres.h"
#include "nodes/parsenodes.h"
#include "utils/rel.h"

/* Is the calling role subject to row-level security on the table?  The decision is
 * PostgreSQL's own (check_enable_rls): false for a role with BYPASSRLS, a superuser and a
 * table owner when the table does not FORCE row-level security, and for a table without it.
 * With row_security = off a role the policy applies to gets the PostgreSQL error (42501)
 * instead of a result, as an affected ordinary query does. Use it in a function that takes
 * a table or an index and returns rows of it: the function is not planned like a query on the
 * table, so the policy would not be applied to it. */
extern bool cuvs_rls_applies_to_caller(Oid table_oid);

/* Plan time: must a GPU path that does not apply the policy itself be left out for this
 * relation?  True when the plan carries security quals for it (a policy the caller is subject
 * to), or the caller is subject to row-level security on it. A path that evaluates the quals
 * of the relation on every row (the filtered and the transient brute-force CustomScan) would run
 * an ordinary qual on rows the policy hides before the policy decides. */
extern bool cuvs_rls_plan_protected(const RangeTblEntry *rte);

/* Visibility through the policy, decided by PostgreSQL: the queries run as the calling role under
 * the snapshot of the calling statement, against the table only (not its children). TIDs are
 * encoded block << 16 | offset.
 *   cuvs_rls_visible_of  the subset of `keys` that is a row visible to the caller, sorted
 *                        (allocated in the caller's context; never longer than `keys`)
 *   cuvs_rls_scan_*      every row of the table visible to the caller, streamed in chunks of at most
 *                        `cap` sorted keys: a chunk is the only memory that depends on the size of the
 *                        table, so no table is too large for it. While a scan is open an SPI
 *                        connection is open; end it on the same path that began it. */
extern uint64_t *cuvs_rls_visible_of(Oid heap_oid, const uint64_t *keys, int64 n, int64 *n_out);
extern bool cuvs_rls_key_in(const uint64_t *sorted, int64 n, uint64_t key);

typedef struct CuvsRlsScan CuvsRlsScan;
#define CUVS_RLS_CHUNK_KEYS (1 << 20)   /* 8 MiB of keys */
extern int cuvs_rls_exact_chunk_keys;    /* cuvs.rls_exact_chunk_keys, superuser-settable */
extern int64 cuvs_rls_chunk_keys(void);
extern CuvsRlsScan *cuvs_rls_scan_begin(Oid heap_oid);
extern bool cuvs_rls_scan_next(CuvsRlsScan *s, uint64_t *buf, int64 cap, int64 *n_out);
extern void cuvs_rls_scan_end(CuvsRlsScan *s);

/* Every row of the table visible to the caller (only those named by `keys`, sorted or not, when it is not NULL), with the value of the index key (NULL keys skipped), one
 * call of `fn` per row: the table's own answer, for a state the GPU daemon cannot answer from (no
 * brute-force data for the index, a sharded index). `vec` is valid for the call only; fn may allocate. */
typedef void (*CuvsRlsVectorFn)(void *arg, uint64_t tid, Datum vec);
extern void cuvs_rls_foreach_vector(Oid heap_oid, Oid index_oid, const uint64_t *keys, int64 nkeys,
                                    CuvsRlsVectorFn fn, void *arg);

/* Does the session's temporary schema hold a relation or a type (the two kinds of name a lookup finds there for a name without a schema)?
 * And does evaluating the key of the index run the owner's functions (an expression or a predicate)? The table pass refuses to evaluate
 * the second while the first is true: see cuvs_rls.c. */
extern bool cuvs_rls_session_has_temp_names(void);
extern bool cuvs_rls_index_runs_owner_code(Relation index);

#endif

#ifndef CUVS_RLS_H
#define CUVS_RLS_H

#include "postgres.h"
#include "nodes/parsenodes.h"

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

/* Upper bound on the rows one call may collect as visible (8 bytes each). */
#define CUVS_RLS_EXACT_MAX_ROWS (64 * 1024 * 1024)

/* Visibility through the policy, decided by PostgreSQL: the queries run as the calling role under
 * the snapshot of the calling statement, against the table only (not its children). TIDs are
 * encoded block << 16 | offset; the results are sorted, allocated in the caller's context.
 *   cuvs_rls_visible_of  the subset of `keys` that is a row visible to the caller
 *   cuvs_rls_visible_all every row of the table visible to the caller (errors above the bound) */
extern uint64_t *cuvs_rls_visible_of(Oid heap_oid, const uint64_t *keys, int64 n, int64 *n_out);
extern uint64_t *cuvs_rls_visible_all(Oid heap_oid, int64 *n_out);
extern bool cuvs_rls_key_in(const uint64_t *sorted, int64 n, uint64_t key);

#endif

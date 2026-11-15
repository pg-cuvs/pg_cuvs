/* Row-level security decisions shared by the GPU result paths (see cuvs_rls.h). */
#include "postgres.h"
#include "nodes/parsenodes.h"
#include "utils/rls.h"
#include "cuvs_rls.h"

bool
cuvs_rls_applies_to_caller(Oid table_oid)
{
    /* noError = false: row_security = off for a role the policy applies to raises 42501. */
    return check_enable_rls(table_oid, InvalidOid, false) == RLS_ENABLED;
}

bool
cuvs_rls_plan_protected(const RangeTblEntry *rte)
{
    if (rte->securityQuals != NIL)
        return true;
    /* The security quals are the precise sign; the second test is a net for a plan whose
     * security quals were not attached to this entry. Anything it cannot rule out stays out. */
    return rte->rtekind == RTE_RELATION &&
           check_enable_rls(rte->relid, InvalidOid, true) == RLS_ENABLED;
}

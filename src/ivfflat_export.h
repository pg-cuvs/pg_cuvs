/*
 * ivfflat_export.h — Export GPU-trained IVF-Flat clusters into a real
 * pgvector IVFFlat index (D-07a / WBS 2.1).
 */
#ifndef PG_CUVS_IVFFLAT_EXPORT_H
#define PG_CUVS_IVFFLAT_EXPORT_H

#include "postgres.h"
#include "fmgr.h"

extern Datum pg_cuvs_build_ivfflat(PG_FUNCTION_ARGS);

#endif /* PG_CUVS_IVFFLAT_EXPORT_H */

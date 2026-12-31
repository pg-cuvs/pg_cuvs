/*
 * ivfflat_export.h — Export GPU-trained IVF-Flat clusters into a real
 * pgvector IVFFlat index and shared on-disk IVFFlat binary layout definitions.
 */
#ifndef PG_CUVS_IVFFLAT_EXPORT_H
#define PG_CUVS_IVFFLAT_EXPORT_H

#include "postgres.h"
#include "fmgr.h"
#include "storage/block.h"

#include <string.h>

/* pgvector IVFFlat on-disk binary constants (pgvector src/ivfflat.h) */
#define PGV_IVFFLAT_VERSION         1u
#define PGV_IVFFLAT_MAGIC_NUMBER    0x14FF1A7u
#define PGV_IVFFLAT_PAGE_ID         0xFF84u
#define PGV_IVFFLAT_MIN_LISTS       1
#define PGV_IVFFLAT_MAX_LISTS       32768
#define PGV_IVFFLAT_VECTOR_MAX_DIM  2000
#define PGV_IVFFLAT_HALFVEC_MAX_DIM 4000
#define PGV_IVFFLAT_BIT_MAX_DIM     64000

typedef struct PgvIvfflatMetaPageData
{
    uint32 magicNumber;
    uint32 version;
    uint16 dimensions;
    uint16 lists;
} PgvIvfflatMetaPageData;

typedef struct PgvIvfflatPageOpaqueData
{
    BlockNumber nextblkno;
    uint16      unused;
    uint16      page_id;
} PgvIvfflatPageOpaqueData;

/* First 8 bytes of IvfflatListData; varlena center follows immediately at offset 8. */
typedef struct PgvIvfflatListHeader
{
    BlockNumber startPage;
    BlockNumber insertPage;
} PgvIvfflatListHeader;

typedef struct PgvVector
{
    int32  vl_len_;
    int16  dim;
    int16  unused;
    float  x[FLEXIBLE_ARRAY_MEMBER];
} PgvVector;

typedef struct PgvHalfVector
{
    int32   vl_len_;
    int16   dim;
    int16   unused;
    uint16  x[FLEXIBLE_ARRAY_MEMBER];
} PgvHalfVector;

/* Portable IEEE 754 binary16 -> float32 decoder shared by export and cosine audit. */
static inline float
ivf_half_to_float(uint16 h)
{
    uint32 sign = ((uint32) (h & 0x8000u)) << 16;
    uint32 exp  = (h >> 10) & 0x1Fu;
    uint32 mant = h & 0x03FFu;
    uint32 bits;
    float  f;

    if (exp == 0)
    {
        if (mant == 0)
            bits = sign;
        else
        {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0)
            {
                mant <<= 1;
                exp--;
            }
            mant &= 0x03FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    }
    else if (exp == 31)
        bits = sign | 0x7F800000u | (mant << 13);
    else
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    memcpy(&f, &bits, sizeof(f));
    return f;
}

extern Datum pg_cuvs_build_ivfflat(PG_FUNCTION_ARGS);

#endif /* PG_CUVS_IVFFLAT_EXPORT_H */

/*
 * test_cuvs_util.c — standalone unit tests for src/cuvs_util.{h,c}.
 *
 * No framework, no PostgreSQL, no CUDA. Build + run via `make test-unit`.
 * Returns non-zero on any failure.
 */

#include "cuvs_util.h"
#include "cuvs_ipc.h"   /* CUVS_STATUS_* values */
#include "cuvs_admission_contract.h"   /* CuvsAdmissionReason (breaker tests) */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stddef.h>
#include <sys/stat.h>   /* mkdir: the fake cgroup tree */
#include <unistd.h>     /* getpid */

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT(cond, msg) do {                                          \
    if (cond) {                                                         \
        g_pass++;                                                       \
    } else {                                                            \
        g_fail++;                                                       \
        fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
    }                                                                   \
} while (0)

static void
test_tid_roundtrip(void)
{
    struct { uint32_t block; uint16_t offset; } cases[] = {
        { 0,          0 },
        { 0,          0xFFFF },
        { 1,          1 },
        { 0xFFFFFFFFu, 0 },
        { 0xFFFFFFFFu, 0xFFFF },
        { 123456,     7 },
        { 0x00ABCDEFu, 0x1234 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        uint64_t enc = cuvs_tid_encode(cases[i].block, cases[i].offset);
        uint32_t block;
        uint16_t offset;
        cuvs_tid_decode(enc, &block, &offset);
        ASSERT(block == cases[i].block, "tid block roundtrip");
        ASSERT(offset == cases[i].offset, "tid offset roundtrip");
    }

    /* Explicit bit-layout check: block<<16 | offset */
    ASSERT(cuvs_tid_encode(0xABCD, 0x1234) == (((uint64_t)0xABCD << 16) | 0x1234),
           "tid encode bit layout");
}

static void
test_parse_index_filename(void)
{
    uint32_t db = 999, ix = 999;

    ASSERT(cuvs_parse_index_filename("16384_24576.cagra", &db, &ix) == 0,
           "valid filename parses");
    ASSERT(db == 16384 && ix == 24576, "valid filename values");

    db = ix = 999;
    ASSERT(cuvs_parse_index_filename("1_2.cagra", &db, &ix) == 0, "minimal valid");
    ASSERT(db == 1 && ix == 2, "minimal valid values");

    /* Invalid inputs */
    ASSERT(cuvs_parse_index_filename(NULL, &db, &ix) == -1, "null name");
    ASSERT(cuvs_parse_index_filename("16384_24576.tids", &db, &ix) == -1,
           "wrong suffix (.tids)");
    ASSERT(cuvs_parse_index_filename(".cagra", &db, &ix) == -1, "suffix only");
    ASSERT(cuvs_parse_index_filename("16384.cagra", &db, &ix) == -1,
           "missing underscore");
    ASSERT(cuvs_parse_index_filename("notanumber_x.cagra", &db, &ix) == -1,
           "non-numeric fields");
    ASSERT(cuvs_parse_index_filename("16384_24576.cagra.bak", &db, &ix) == -1,
           "trailing extension");
    ASSERT(cuvs_parse_index_filename("", &db, &ix) == -1, "empty string");

    /* More adversarial separators / missing fields */
    ASSERT(cuvs_parse_index_filename("16384__24576.cagra", &db, &ix) == -1,
           "double underscore");
    ASSERT(cuvs_parse_index_filename("16384_.cagra", &db, &ix) == -1,
           "missing second oid");
    ASSERT(cuvs_parse_index_filename("_24576.cagra", &db, &ix) == -1,
           "missing first oid");

    /* Boundary: 0_0 is a structurally valid name (OID 0 never occurs in
     * practice, but the parser must not special-case it). */
    db = ix = 999;
    ASSERT(cuvs_parse_index_filename("0_0.cagra", &db, &ix) == 0, "zero oids parse");
    ASSERT(db == 0 && ix == 0, "zero oids values");

    /* Phase 3F: shard artifacts ("<db>_<idx>.sNNN.cagra") must NOT be parsed as
     * an unsharded index, even though they end in ".cagra". */
    ASSERT(cuvs_parse_index_filename("16384_24576.s000.cagra", &db, &ix) == -1,
           "reject shard artifact .s000.cagra");
    ASSERT(cuvs_parse_index_filename("1_2.s015.cagra", &db, &ix) == -1,
           "reject shard artifact .s015.cagra");
}

/*
 * #77: the daemon reads offsetof(CuvsCmdFrame, op) bytes, validates the magic
 * and version, and only then reads the rest. That two-stage read is what turns
 * a daemon/extension skew into a named error instead of a silently
 * misinterpreted struct — so the layout it depends on is pinned here.
 */
static void
test_proto_frame_layout(void)
{
    ASSERT(offsetof(CuvsCmdFrame, proto_magic) == 0,
           "proto_magic must be the first frame field");
    ASSERT(offsetof(CuvsCmdFrame, proto_version) == sizeof(uint32_t),
           "proto_version must directly follow proto_magic");
    ASSERT(offsetof(CuvsCmdFrame, op) == 2 * sizeof(uint32_t),
           "op must follow the 8-byte protocol prologue");

    /* Reverse-direction detection: an old daemon reads our magic as `op`, so
     * the magic must not collide with any op code it might dispatch on. */
    ASSERT(CUVS_PROTO_MAGIC > 1000u, "magic must not collide with an op code");
    ASSERT(CUVS_PROTO_VERSION >= 1u, "protocol version starts at 1");
}

static void
test_status_str(void)
{
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_PROTO_MISMATCH), "proto_mismatch") == 0,
           "status proto_mismatch");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_OK), "ok") == 0, "status ok");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_ERROR), "error") == 0, "status error");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_OOM_FALLBACK), "oom_fallback") == 0,
           "status oom_fallback");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_GPU_SEARCH_FAILED), "gpu_search_failed") == 0,
           "status gpu_search_failed");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_NOT_FOUND), "not_found") == 0,
           "status not_found");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_UNAVAILABLE), "unavailable") == 0,
           "status unavailable");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_BUILD_FAILED), "build_failed") == 0,
           "status build_failed");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_PERSIST_FAILED), "persist_failed") == 0,
           "status persist_failed");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_DIM_MISMATCH), "dim_mismatch") == 0,
           "status dim_mismatch");
    ASSERT(strcmp(cuvs_status_str(42), "unknown") == 0, "status out-of-range");
    ASSERT(strcmp(cuvs_status_str(-1), "unknown") == 0, "status negative");
}

static void
test_u64_sorted_set(void)
{
    uint64_t values[] = {9, 1, 7, 1, 3};

    /* Given an unordered whitelist with a duplicate, when it is normalized. */
    cuvs_u64_sort(values, sizeof(values) / sizeof(values[0]));

    /* Then membership is independent of caller order and absent values stay absent. */
    ASSERT(values[0] == 1 && values[1] == 1 && values[2] == 3
           && values[3] == 7 && values[4] == 9,
           "u64 set sorts ascending");
    ASSERT(cuvs_u64_contains(values, 5, 1) == 1, "u64 set finds first duplicate");
    ASSERT(cuvs_u64_contains(values, 5, 7) == 1, "u64 set finds interior value");
    ASSERT(cuvs_u64_contains(values, 5, 8) == 0, "u64 set rejects absent value");
}

static void
test_circuit_breaker(void)
{
    const uint32_t oid = 7;
    const int threshold = 3;

    cuvs_circuit_reset_all();
    ASSERT(cuvs_n_circuit_breakers == 0, "reset_all zeroes count");
    ASSERT(cuvs_circuit_is_open(oid) == 0, "fresh breaker is closed");

    /* Errors below threshold do not trip */
    cuvs_circuit_record_error(oid, threshold);
    cuvs_circuit_record_error(oid, threshold);
    ASSERT(cuvs_circuit_is_open(oid) == 0, "below threshold stays closed");

    /* Reaching threshold trips it open */
    cuvs_circuit_record_error(oid, threshold);
    ASSERT(cuvs_circuit_is_open(oid) == 1, "threshold trips open");

    /* record_success clears the error count but not the open flag */
    cuvs_circuit_record_success(oid);
    ASSERT(cuvs_circuit_is_open(oid) == 1, "success leaves open flag set");

    /* reset clears both */
    cuvs_circuit_reset(oid);
    ASSERT(cuvs_circuit_is_open(oid) == 0, "reset clears open flag");

    /* After reset, must accumulate threshold errors again to trip */
    cuvs_circuit_record_error(oid, threshold);
    cuvs_circuit_record_error(oid, threshold);
    ASSERT(cuvs_circuit_is_open(oid) == 0, "post-reset below threshold closed");

    /* Independent OIDs tracked separately */
    cuvs_circuit_reset_all();
    cuvs_circuit_record_error(1, threshold);
    cuvs_circuit_record_error(1, threshold);
    cuvs_circuit_record_error(1, threshold);
    ASSERT(cuvs_circuit_is_open(1) == 1, "oid 1 open");
    ASSERT(cuvs_circuit_is_open(2) == 0, "oid 2 unaffected");

    /* reset_all zeroes everything between cases */
    cuvs_circuit_reset_all();
    ASSERT(cuvs_circuit_is_open(1) == 0, "reset_all clears oid 1");
    ASSERT(cuvs_n_circuit_breakers == 0, "reset_all count back to zero");
}

static void
test_circuit_breaker_status_classification(void)
{
    const uint32_t oid = 8;
    const int threshold = 2;

    /* Given a fresh breaker, user/config and cancellation statuses are neutral. */
    cuvs_circuit_reset_all();

    /* When each neutral status is recorded. */
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_OK);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_CANCELED);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_DIM_MISMATCH);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_METRIC_MISMATCH);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_STALE);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_SEARCH_RETRY);
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_NO_VECTORS);

    /* Then they do not consume the error budget. */
    ASSERT(cuvs_n_circuit_breakers == 0, "neutral statuses do not create breaker state");

    /* Given repeatable daemon failures. */
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_PROTO_MISMATCH);

    /* When the threshold is reached by another repeatable failure. */
    cuvs_circuit_record_status(oid, threshold, CUVS_STATUS_UNAVAILABLE);

    /* Then the breaker opens for the affected index. */
    ASSERT(cuvs_circuit_is_open(oid) == 1, "repeatable search statuses trip breaker");
}

/* UC-2 fake clock: every breaker call below passes `now` explicitly. */
#define CB_T0   1000
#define CB_TTL  30

static const CuvsCircuitBreaker *
cb_find(uint32_t oid)
{
    for (int i = 0; i < cuvs_n_circuit_breakers; i++)
        if (cuvs_circuit_breakers[i].index_oid == oid)
            return &cuvs_circuit_breakers[i];
    return NULL;
}

/* Trip `oid` at CB_T0 with `threshold` failures of (status, reason). */
static void
cb_trip(uint32_t oid, int threshold, int status, int reason)
{
    for (int i = 0; i < threshold; i++)
        cuvs_circuit_record_status_reason(oid, threshold, status, reason, CB_T0);
}

static void
test_circuit_transient_ttl_half_open(void)
{
    const uint32_t oid = 21;
    const int threshold = 3;
    const CuvsCircuitBreaker *b;

    /* Arrange: a breaker opened by a transient admission reason (AR1). */
    cuvs_circuit_reset_all();
    cb_trip(oid, threshold, CUVS_STATUS_OOM_FALLBACK, CUVS_ADMISSION_AR1);
    b = cb_find(oid);

    /* Assert: transient + opened_at recorded at the trip. */
    ASSERT(b != NULL && b->transient == 1, "ttl: transient trip records transient=1");
    ASSERT(b != NULL && b->opened_at == CB_T0, "ttl: transient trip records opened_at");

    /* Act/Assert: still open one second before the TTL. */
    ASSERT(cuvs_circuit_state(oid, CB_T0 + CB_TTL - 1, CB_TTL) == CUVS_CIRCUIT_OPEN,
           "ttl: open at t+29");
    ASSERT(b->half_open_count == 0, "ttl: no half-open before TTL");

    /* Act/Assert: half-open exactly at the TTL; count once per transition. */
    ASSERT(cuvs_circuit_state(oid, CB_T0 + CB_TTL, CB_TTL) == CUVS_CIRCUIT_HALF_OPEN,
           "ttl: half-open at t+30");
    ASSERT(b->half_open_count == 1, "ttl: half_open_count increments on transition");
    ASSERT(cuvs_circuit_state(oid, CB_T0 + CB_TTL + 5, CB_TTL) == CUVS_CIRCUIT_HALF_OPEN,
           "ttl: stays half-open on later observation");
    ASSERT(b->half_open_count == 1, "ttl: repeated observation does not recount");
    ASSERT(cuvs_circuit_is_open(oid) == 0, "ttl: plan-time is_open false while half-open");

    /* Act: the half-open GPU attempt succeeds. Assert: closed. */
    cuvs_circuit_record_success(oid);
    ASSERT(cuvs_circuit_state(oid, CB_T0 + CB_TTL + 6, CB_TTL) == CUVS_CIRCUIT_CLOSED,
           "ttl: success in half-open closes");
    ASSERT(b->consecutive_errors == 0 && b->open == 0, "ttl: close zeroes errors and open");
    ASSERT(b->half_open_count == 1, "ttl: count survives close");
}

static void
test_circuit_half_open_failure_reopens(void)
{
    const uint32_t oid = 22;
    const int threshold = 3;
    const int64_t t1 = CB_T0 + CB_TTL;   /* half-open moment */
    const int64_t t2 = t1 + 2;           /* probe failure moment */
    const CuvsCircuitBreaker *b;

    /* Arrange: transient breaker driven to half-open. */
    cuvs_circuit_reset_all();
    cb_trip(oid, threshold, CUVS_STATUS_OOM_FALLBACK, CUVS_ADMISSION_NONE);
    ASSERT(cuvs_circuit_state(oid, t1, CB_TTL) == CUVS_CIRCUIT_HALF_OPEN,
           "reopen: OOM_FALLBACK w/o reason half-opens");

    /* Act: the probe fails transiently (ATT). */
    cuvs_circuit_record_status_reason(oid, threshold, CUVS_STATUS_ERROR,
                                      CUVS_ADMISSION_ATT, t2);
    b = cb_find(oid);

    /* Assert: re-opened, TTL restarted from t2. */
    ASSERT(b != NULL && b->opened_at == t2, "reopen: transient failure renews opened_at");
    ASSERT(cuvs_circuit_state(oid, t2 + CB_TTL - 1, CB_TTL) == CUVS_CIRCUIT_OPEN,
           "reopen: TTL restarts (open at t2+29)");
    ASSERT(cuvs_circuit_state(oid, t2 + CB_TTL, CB_TTL) == CUVS_CIRCUIT_HALF_OPEN,
           "reopen: half-open again at t2+30");
    ASSERT(b->half_open_count == 2, "reopen: second transition counted");

    /* Act: this probe fails permanently (protocol skew). */
    cuvs_circuit_record_status_reason(oid, threshold, CUVS_STATUS_PROTO_MISMATCH,
                                      CUVS_ADMISSION_NONE, t2 + CB_TTL + 1);

    /* Assert: permanent now — no TTL recovery. */
    ASSERT(b->transient == 0, "reopen: permanent probe failure records transient=0");
    ASSERT(cuvs_circuit_state(oid, t2 + 100 * CB_TTL, CB_TTL) == CUVS_CIRCUIT_OPEN,
           "reopen: permanent re-open stays open after TTL");
}

static void
test_circuit_permanent_stays_open(void)
{
    const int threshold = 2;
    struct { int status; int reason; const char *msg; } cases[] = {
        { CUVS_STATUS_ERROR,          CUVS_ADMISSION_AR0,  "permanent: AR0 stays open" },
        { CUVS_STATUS_PROTO_MISMATCH, CUVS_ADMISSION_NONE, "permanent: PROTO_MISMATCH stays open" },
        { CUVS_STATUS_ERROR,          CUVS_ADMISSION_NONE, "permanent: generic ERROR stays open" },
        { CUVS_STATUS_UNAVAILABLE,    CUVS_ADMISSION_NONE, "permanent: UNAVAILABLE stays open" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        const uint32_t oid = 30 + (uint32_t) i;
        const CuvsCircuitBreaker *b;

        cuvs_circuit_reset_all();
        cb_trip(oid, threshold, cases[i].status, cases[i].reason);
        b = cb_find(oid);

        ASSERT(b != NULL && b->transient == 0 && b->opened_at == CB_T0,
               "permanent: trip records transient=0 and opened_at");
        ASSERT(cuvs_circuit_state(oid, CB_T0 + 1000 * CB_TTL, CB_TTL) == CUVS_CIRCUIT_OPEN,
               cases[i].msg);
        ASSERT(cuvs_circuit_state(oid, CB_T0 + 1000 * CB_TTL, 0) == CUVS_CIRCUIT_OPEN,
               "permanent: TTL 0 does not half-open a permanent breaker");
        ASSERT(b->half_open_count == 0, "permanent: never counts a half-open");

        /* Only the manual reset closes it. */
        cuvs_circuit_reset(oid);
        ASSERT(cuvs_circuit_state(oid, CB_T0, CB_TTL) == CUVS_CIRCUIT_CLOSED,
               "permanent: manual reset closes");
    }
}

static void
test_circuit_ttl_zero(void)
{
    const uint32_t oid = 40;

    cuvs_circuit_reset_all();
    cb_trip(oid, 1, CUVS_STATUS_OOM_FALLBACK, CUVS_ADMISSION_OOM);
    ASSERT(cuvs_circuit_state(oid, CB_T0, 0) == CUVS_CIRCUIT_HALF_OPEN,
           "ttl0: transient breaker half-opens immediately");
    ASSERT(cb_find(oid)->half_open_count == 1, "ttl0: transition counted");
}

static void
test_circuit_reason_classification(void)
{
    /* Transient admission reasons, regardless of the carrying status. */
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR1) == 1, "class: AR1 transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR2) == 1, "class: AR2 transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR3) == 1, "class: reload AR3 transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR4) == 1, "class: reload AR4 transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR5) == 1, "class: AR5 transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_OOM) == 1, "class: OOM transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_ATT) == 1, "class: ATT transient");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_OOM_FALLBACK, CUVS_ADMISSION_NONE) == 1,
           "class: OOM_FALLBACK without reason transient");
    /* Was reported as OOM_FALLBACK until it had its own status: the breaker keeps treating it so. */
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_GPU_SEARCH_FAILED, CUVS_ADMISSION_NONE) == 1,
           "class: GPU_SEARCH_FAILED transient like OOM_FALLBACK");

    /* Permanent. */
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_AR0) == 0, "class: AR0 permanent");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_PROTO_MISMATCH, CUVS_ADMISSION_NONE) == 0,
           "class: PROTO_MISMATCH (12) permanent");
    ASSERT(CUVS_STATUS_PROTO_MISMATCH == 12, "class: PROTO_MISMATCH wire value is 12");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_ERROR, CUVS_ADMISSION_NONE) == 0,
           "class: generic ERROR without reason permanent");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_UNAVAILABLE, CUVS_ADMISSION_NONE) == 0,
           "class: UNAVAILABLE without reason permanent");

    /* Reload (AR3/AR4) and OOM/ATT trips end up TTL-eligible end to end. */
    {
        const int reasons[] = { CUVS_ADMISSION_AR3, CUVS_ADMISSION_AR4,
                                CUVS_ADMISSION_OOM, CUVS_ADMISSION_ATT };
        for (size_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++)
        {
            const uint32_t oid = 50 + (uint32_t) i;
            cuvs_circuit_reset_all();
            cb_trip(oid, 2, CUVS_STATUS_ERROR, reasons[i]);
            ASSERT(cuvs_circuit_state(oid, CB_T0 + CB_TTL, CB_TTL) == CUVS_CIRCUIT_HALF_OPEN,
                   "class: AR3/AR4/OOM/ATT trip half-opens after TTL");
        }
    }

    /* Not-counted statuses stay neutral even when a transient reason rides along. */
    {
        const int neutral[] = { CUVS_STATUS_OK, CUVS_STATUS_CANCELED, CUVS_STATUS_DIM_MISMATCH,
                                CUVS_STATUS_METRIC_MISMATCH, CUVS_STATUS_STALE,
                                CUVS_STATUS_NO_VECTORS, CUVS_STATUS_SEARCH_RETRY };
        cuvs_circuit_reset_all();
        for (size_t i = 0; i < sizeof(neutral) / sizeof(neutral[0]); i++)
            cuvs_circuit_record_status_reason(60, 1, neutral[i], CUVS_ADMISSION_AR1, CB_T0);
        ASSERT(cuvs_n_circuit_breakers == 0, "class: not-counted statuses create no state");
    }
}

static void
test_circuit_exec_action(void)
{
    ASSERT(cuvs_circuit_exec_action(CUVS_CIRCUIT_OPEN) == CUVS_CIRCUIT_EXEC_ERROR,
           "exec: OPEN raises an error");
    ASSERT(cuvs_circuit_exec_action(CUVS_CIRCUIT_HALF_OPEN) == CUVS_CIRCUIT_EXEC_TRY_GPU,
           "exec: HALF_OPEN tries the GPU");
    ASSERT(cuvs_circuit_exec_action(CUVS_CIRCUIT_CLOSED) == CUVS_CIRCUIT_EXEC_TRY_GPU,
           "exec: CLOSED tries the GPU");
    ASSERT(strcmp(cuvs_circuit_state_name(CUVS_CIRCUIT_CLOSED), "closed") == 0, "exec: name closed");
    ASSERT(strcmp(cuvs_circuit_state_name(CUVS_CIRCUIT_OPEN), "open") == 0, "exec: name open");
    ASSERT(strcmp(cuvs_circuit_state_name(CUVS_CIRCUIT_HALF_OPEN), "half_open") == 0,
           "exec: name half_open");
}

static void
test_crc32(void)
{
    /* Standard CRC-32 (IEEE 802.3) check vectors. */
    ASSERT(cuvs_crc32("", 0) == 0x00000000u, "crc32 empty");
    ASSERT(cuvs_crc32("123456789", 9) == 0xCBF43926u, "crc32 check string");
    ASSERT(cuvs_crc32("a", 1) == 0xE8B7BE43u, "crc32 single byte");

    /* Sensitivity: a one-byte change must change the crc. */
    ASSERT(cuvs_crc32("123456789", 9) != cuvs_crc32("123456780", 9),
           "crc32 detects single-byte diff");
}

/* Reference: the original byte-at-a-time table loop. The fast implementation
 * must produce the same value for every length and alignment. */
static uint32_t
ref_crc32(const unsigned char *p, size_t len)
{
    static uint32_t t[256];
    static int init = 0;
    uint32_t c = 0xFFFFFFFFu;
    if (!init)
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t v = i;
            for (int k = 0; k < 8; k++)
                v = (v & 1) ? (0xEDB88320u ^ (v >> 1)) : (v >> 1);
            t[i] = v;
        }
        init = 1;
    }
    for (size_t i = 0; i < len; i++)
        c = t[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static unsigned char *
random_bytes(size_t n, unsigned seed)
{
    unsigned char *b = malloc(n ? n : 1);
    uint32_t x = seed * 2654435761u + 1u;
    for (size_t i = 0; i < n; i++)
    {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        b[i] = (unsigned char)x;
    }
    return b;
}

static void
test_crc32_fast_matches_reference(void)
{
    unsigned char *b = random_bytes(200003, 7);
    int bad = 0;

    /* every length 0..70 at every start offset 0..7 (alignment) */
    for (size_t off = 0; off < 8; off++)
        for (size_t len = 0; len <= 70; len++)
            if (cuvs_crc32(b + off, len) != ref_crc32(b + off, len))
                bad++;
    ASSERT(bad == 0, "crc32 fast == reference for len 0..70, offsets 0..7");

    ASSERT(cuvs_crc32(b + 3, 200000) == ref_crc32(b + 3, 200000),
           "crc32 fast == reference on 200 KB unaligned");

    /* streaming split at odd points equals one call */
    {
        uint32_t s = cuvs_crc32_stream_begin();
        s = cuvs_crc32_stream_update(s, b, 13);
        s = cuvs_crc32_stream_update(s, b + 13, 0);
        s = cuvs_crc32_stream_update(s, b + 13, 99990);
        s = cuvs_crc32_stream_update(s, b + 100003, 100000);
        ASSERT(cuvs_crc32_stream_end(s) == ref_crc32(b, 200003),
               "crc32 stream split at odd points == reference");
    }
    free(b);
}

static void
test_crc32_combine(void)
{
    unsigned char *b = random_bytes(70001, 11);
    size_t splits[] = { 0, 1, 7, 8, 9, 4096, 35000, 70000, 70001 };
    int bad = 0;

    for (size_t i = 0; i < sizeof(splits) / sizeof(splits[0]); i++)
    {
        size_t a = splits[i], blen = 70001 - a;
        uint32_t ca = cuvs_crc32(b, a), cb = cuvs_crc32(b + a, blen);
        if (cuvs_crc32_combine(ca, cb, blen) != cuvs_crc32(b, 70001))
            bad++;
    }
    ASSERT(bad == 0, "crc32_combine(crc(A), crc(B), |B|) == crc(A||B) at every split");
    ASSERT(cuvs_crc32_combine(0xDEADBEEFu, cuvs_crc32("", 0), 0) == 0xDEADBEEFu,
           "crc32_combine with empty B is identity");
    ASSERT(cuvs_crc32_combine(cuvs_crc32("", 0), cuvs_crc32(b, 5), 5) == cuvs_crc32(b, 5),
           "crc32_combine with empty A returns crc(B)");
    free(b);
}

static void
test_crc32_parallel(void)
{
    size_t lens[] = { 0, 1, 7, 8, 9, 1000, 100003 };
    size_t chunks[] = { 1, 7, 64, 4096, 1u << 20 };
    int threads[] = { 0, 1, 2, 3, 8 };
    unsigned char *b = random_bytes(100004, 23);
    int bad = 0, cases = 0;

    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++)
        for (size_t ci = 0; ci < sizeof(chunks) / sizeof(chunks[0]); ci++)
            for (size_t ti = 0; ti < sizeof(threads) / sizeof(threads[0]); ti++)
            {
                /* +1: unaligned start */
                uint32_t want = ref_crc32(b + 1, lens[li]);
                uint32_t got = cuvs_crc32_parallel_ex(b + 1, lens[li], threads[ti], chunks[ci]);
                cases++;
                if (got != want)
                    bad++;
            }
    ASSERT(bad == 0, "crc32_parallel_ex == reference over lengths x chunk sizes x thread counts");
    ASSERT(cases == 175, "crc32_parallel_ex case count");
    ASSERT(cuvs_crc32_parallel(b, 100004, 4) == ref_crc32(b, 100004),
           "crc32_parallel (8 MiB chunks) == reference below one chunk");
    free(b);
}

/* A body larger than one 8 MiB crc chunk: the read-side verification runs
 * the chunked parallel crc. Round trip must be exact, and a flipped byte in
 * a later chunk must still be rejected. */
static void
test_vectors_read_multichunk(void)
{
    const int64_t  n = 4000;
    const uint32_t dim = 768;   /* 12.3 MB body = 2 chunks */
    size_t body = (size_t)n * dim * sizeof(float);
    unsigned char *raw = random_bytes(body, 31);
    FILE *f = tmpfile();
    CuvsVectorsHeader hdr;
    float *out = NULL;

    ASSERT(f != NULL, "multichunk tmpfile");
    ASSERT(cuvs_vectors_write(f, n, dim, CUVS_METRIC_L2, 7u, (const float *)raw) == 0,
           "multichunk write");
    rewind(f);
    ASSERT(cuvs_vectors_read(f, &hdr, &out) == 0, "multichunk read ok");
    ASSERT(out && memcmp(out, raw, body) == 0, "multichunk body identity");
    ASSERT(hdr.body_crc32 == ref_crc32(raw, body), "multichunk header crc == reference");
    free(out);
    out = NULL;

    /* flip one byte 10 MB into the body (second chunk) */
    fseek(f, (long)(sizeof(CuvsVectorsHeader) + 10000000), SEEK_SET);
    fputc(raw[10000000] ^ 0x5A, f);
    rewind(f);
    ASSERT(cuvs_vectors_read(f, &hdr, &out) != 0, "multichunk corruption in chunk 2 rejected");
    ASSERT(out == NULL, "multichunk rejected read returns no buffer");
    fclose(f);
    free(raw);
}

static void
test_crc_threads(void)
{
    ASSERT(cuvs_crc_threads(0) == 2, "crc threads: unknown cpu count -> 2");
    ASSERT(cuvs_crc_threads(1) == 2, "crc threads: 1 cpu -> 2");
    ASSERT(cuvs_crc_threads(8) == 2, "crc threads: 8 cpu -> 2");
    ASSERT(cuvs_crc_threads(14) == 4, "crc threads: 14 cpu -> 4");
    ASSERT(cuvs_crc_threads(24) == 8, "crc threads: 24 cpu -> 8");
    ASSERT(cuvs_crc_threads(200) == 8, "crc threads: 200 cpu -> 8");
}

static void
test_tids_roundtrip(void)
{
    const int64_t  n = 5;
    const uint32_t dim = 128, metric = 1;
    uint64_t tids[5] = { 0, 1, 0xFFFFFFFFFFFFFFFFull, 42, 0xABCDEF01ull };

    FILE *f = tmpfile();
    ASSERT(f != NULL, "tmpfile open (write)");
    ASSERT(cuvs_tids_write(f, n, dim, metric, tids) == 0, "tids_write ok");
    rewind(f);

    CuvsTidsHeader hdr;
    uint64_t *out = NULL;
    ASSERT(cuvs_tids_read(f, &hdr, &out) == 0, "tids_read ok");
    ASSERT(hdr.magic == CUVS_TIDS_MAGIC, "rt magic");
    ASSERT(hdr.version == CUVS_TIDS_VERSION, "rt version");
    ASSERT(hdr.n_vecs == n, "rt n_vecs");
    ASSERT(hdr.dim == dim, "rt dim");
    ASSERT(hdr.metric == metric, "rt metric");
    ASSERT(hdr.reserved == 0, "rt reserved zero");
    if (out)
    {
        ASSERT(memcmp(out, tids, sizeof(tids)) == 0, "rt tids body identity");
        free(out);
    }
    fclose(f);
}

/* Write a valid .tids into a tmpfile, optionally let the caller corrupt the
 * raw bytes, then assert cuvs_tids_read rejects it. */
static void
test_tids_rejections(void)
{
    const int64_t  n = 4;
    const uint32_t dim = 16, metric = 0;
    uint64_t tids[4] = { 10, 20, 30, 40 };

    /* bad magic */
    {
        FILE *f = tmpfile();
        cuvs_tids_write(f, n, dim, metric, tids);
        rewind(f);
        uint32_t bad = 0xDEADBEEFu;
        fwrite(&bad, sizeof(bad), 1, f);   /* overwrite magic */
        rewind(f);
        CuvsTidsHeader h; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &h, &o) == -1, "reject bad magic");
        ASSERT(o == NULL, "bad magic leaves out NULL");
        fclose(f);
    }

    /* bad version */
    {
        FILE *f = tmpfile();
        cuvs_tids_write(f, n, dim, metric, tids);
        fseek(f, sizeof(uint32_t), SEEK_SET);  /* version field */
        uint32_t badv = 999u;
        fwrite(&badv, sizeof(badv), 1, f);
        rewind(f);
        CuvsTidsHeader h; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &h, &o) == -1, "reject bad version");
        fclose(f);
    }

    /* n_vecs <= 0 */
    {
        FILE *f = tmpfile();
        cuvs_tids_write(f, n, dim, metric, tids);
        fseek(f, offsetof(CuvsTidsHeader, n_vecs), SEEK_SET);
        int64_t zero = 0;
        fwrite(&zero, sizeof(zero), 1, f);
        rewind(f);
        CuvsTidsHeader h; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &h, &o) == -1, "reject n_vecs<=0");
        fclose(f);
    }

    /* n_vecs > CAP */
    {
        FILE *f = tmpfile();
        cuvs_tids_write(f, n, dim, metric, tids);
        fseek(f, offsetof(CuvsTidsHeader, n_vecs), SEEK_SET);
        int64_t huge = CUVS_TIDS_MAX_VECS + 1;
        fwrite(&huge, sizeof(huge), 1, f);
        rewind(f);
        CuvsTidsHeader h; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &h, &o) == -1, "reject n_vecs>CAP");
        fclose(f);
    }

    /* truncated body: header claims n=4 but only 2 TIDs present */
    {
        FILE *f = tmpfile();
        CuvsTidsHeader h;
        h.magic = CUVS_TIDS_MAGIC; h.version = CUVS_TIDS_VERSION;
        h.n_vecs = n; h.dim = dim; h.metric = metric;
        h.body_crc32 = cuvs_crc32(tids, sizeof(tids)); h.reserved = 0;
        fwrite(&h, sizeof(h), 1, f);
        fwrite(tids, sizeof(uint64_t), 2, f);   /* short body */
        rewind(f);
        CuvsTidsHeader hr; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &hr, &o) == -1, "reject truncated body");
        ASSERT(o == NULL, "truncated body frees alloc");
        fclose(f);
    }

    /* corrupted body: flip a byte so crc mismatches */
    {
        FILE *f = tmpfile();
        cuvs_tids_write(f, n, dim, metric, tids);
        fseek(f, sizeof(CuvsTidsHeader), SEEK_SET);  /* first body byte */
        unsigned char b;
        fread(&b, 1, 1, f);
        fseek(f, sizeof(CuvsTidsHeader), SEEK_SET);
        b ^= 0xFFu;
        fwrite(&b, 1, 1, f);
        rewind(f);
        CuvsTidsHeader h; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &h, &o) == -1, "reject crc mismatch");
        ASSERT(o == NULL, "crc mismatch frees alloc");
        fclose(f);
    }

    /* reserved != 0: valid otherwise, but the reserved field is set */
    {
        FILE *f = tmpfile();
        CuvsTidsHeader h;
        h.magic = CUVS_TIDS_MAGIC; h.version = CUVS_TIDS_VERSION;
        h.n_vecs = n; h.dim = dim; h.metric = metric;
        h.body_crc32 = cuvs_crc32(tids, sizeof(tids)); h.reserved = 1;
        fwrite(&h, sizeof(h), 1, f);
        fwrite(tids, sizeof(uint64_t), (size_t)n, f);
        rewind(f);
        CuvsTidsHeader hr; uint64_t *o = NULL;
        ASSERT(cuvs_tids_read(f, &hr, &o) == -1, "reject reserved != 0");
        ASSERT(o == NULL, "reserved!=0 leaves out NULL");
        fclose(f);
    }
}

/* ---- .vectors sidecar (Phase 3L) — mirrors the .tids tests above ---- */
static void
test_vectors_roundtrip(void)
{
    const int64_t  n = 3;
    const uint32_t dim = 4, metric = CUVS_METRIC_L2;
    /* row-major n*dim float matrix */
    float vecs[3 * 4] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.5f, 0.5f, 0.0f, 0.0f,
        0.25f, 0.25f, 0.25f, 0.25f,
    };

    FILE *f = tmpfile();
    ASSERT(f != NULL, "vectors tmpfile open (write)");
    ASSERT(cuvs_vectors_write(f, n, dim, metric, 0xCAFEF00Du, vecs) == 0, "vectors_write ok");
    rewind(f);

    CuvsVectorsHeader hdr;
    float *out = NULL;
    ASSERT(cuvs_vectors_read(f, &hdr, &out) == 0, "vectors_read ok");
    ASSERT(hdr.magic == CUVS_VECTORS_MAGIC, "rt magic");
    ASSERT(hdr.version == CUVS_VECTORS_VERSION, "rt version");
    ASSERT(hdr.n_vecs == n, "rt n_vecs");
    ASSERT(hdr.dim == dim, "rt dim");
    ASSERT(hdr.metric == metric, "rt metric");
    ASSERT(hdr.base_tids_crc32 == 0xCAFEF00Du, "rt generation token");
    ASSERT(hdr.reserved == 0, "rt reserved zero");
    if (out)
    {
        ASSERT(memcmp(out, vecs, sizeof(vecs)) == 0, "rt vectors body identity");
        free(out);
    }
    fclose(f);
}

static void
test_vectors_rejections(void)
{
    const int64_t  n = 2;
    const uint32_t dim = 4, metric = 0;
    float vecs[2 * 4] = { 1, 2, 3, 4, 5, 6, 7, 8 };

    /* bad magic */
    {
        FILE *f = tmpfile();
        cuvs_vectors_write(f, n, dim, metric, 0, vecs);
        rewind(f);
        uint32_t bad = 0xDEADBEEFu;
        fwrite(&bad, sizeof(bad), 1, f);
        rewind(f);
        CuvsVectorsHeader h; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &h, &o) == -1, "reject bad magic");
        ASSERT(o == NULL, "bad magic leaves out NULL");
        fclose(f);
    }

    /* dim == 0 */
    {
        FILE *f = tmpfile();
        cuvs_vectors_write(f, n, dim, metric, 0, vecs);
        fseek(f, offsetof(CuvsVectorsHeader, dim), SEEK_SET);
        uint32_t zero = 0;
        fwrite(&zero, sizeof(zero), 1, f);
        rewind(f);
        CuvsVectorsHeader h; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &h, &o) == -1, "reject dim==0");
        fclose(f);
    }

    /* dim > CAP */
    {
        FILE *f = tmpfile();
        cuvs_vectors_write(f, n, dim, metric, 0, vecs);
        fseek(f, offsetof(CuvsVectorsHeader, dim), SEEK_SET);
        uint32_t huge = CUVS_VECTORS_MAX_DIM + 1;
        fwrite(&huge, sizeof(huge), 1, f);
        rewind(f);
        CuvsVectorsHeader h; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &h, &o) == -1, "reject dim>CAP");
        fclose(f);
    }

    /* truncated body: header claims n=2 but only 1 vector present */
    {
        FILE *f = tmpfile();
        CuvsVectorsHeader h;
        h.magic = CUVS_VECTORS_MAGIC; h.version = CUVS_VECTORS_VERSION;
        h.n_vecs = n; h.dim = dim; h.metric = metric;
        h.body_crc32 = cuvs_crc32(vecs, sizeof(vecs)); h.base_tids_crc32 = 0; h.reserved = 0;
        fwrite(&h, sizeof(h), 1, f);
        fwrite(vecs, sizeof(float), (size_t)dim, f);   /* short body */
        rewind(f);
        CuvsVectorsHeader hr; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &hr, &o) == CUVS_VECTORS_READ_BAD, "truncated file is defective content");
        ASSERT(o == NULL, "truncated body leaves no alloc");
        fclose(f);
    }

    /* corrupted body: flip a byte so crc mismatches */
    {
        FILE *f = tmpfile();
        cuvs_vectors_write(f, n, dim, metric, 0, vecs);
        fseek(f, sizeof(CuvsVectorsHeader), SEEK_SET);
        unsigned char b;
        fread(&b, 1, 1, f);
        fseek(f, sizeof(CuvsVectorsHeader), SEEK_SET);
        b ^= 0xFFu;
        fwrite(&b, 1, 1, f);
        rewind(f);
        CuvsVectorsHeader h; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &h, &o) == -1, "reject crc mismatch");
        ASSERT(o == NULL, "crc mismatch frees alloc");
        fclose(f);
    }

    /* reserved != 0 */
    {
        FILE *f = tmpfile();
        CuvsVectorsHeader h;
        h.magic = CUVS_VECTORS_MAGIC; h.version = CUVS_VECTORS_VERSION;
        h.n_vecs = n; h.dim = dim; h.metric = metric;
        h.body_crc32 = cuvs_crc32(vecs, sizeof(vecs)); h.base_tids_crc32 = 0; h.reserved = 1;
        fwrite(&h, sizeof(h), 1, f);
        fwrite(vecs, sizeof(float), (size_t)n * dim, f);
        rewind(f);
        CuvsVectorsHeader hr; float *o = NULL;
        ASSERT(cuvs_vectors_read(f, &hr, &o) == -1, "reject reserved != 0");
        ASSERT(o == NULL, "reserved!=0 leaves out NULL");
        fclose(f);
    }
}

/* ---- CAGRA tuning: legacy defaults and the actual dispatch top-k ---- */
static void
test_cagra_search_params(void)
{
    ASSERT(cuvs_cagra_itopk_size(0, 10) == 64, "auto keeps legacy minimum 64");
    ASSERT(cuvs_cagra_itopk_size(0, 64) == 64, "auto keeps aligned k");
    ASSERT(cuvs_cagra_itopk_size(0, 65) == 96, "auto rounds k up to 32");
    ASSERT(cuvs_cagra_itopk_size(0, 100) == 128, "auto keeps legacy k=100");
    ASSERT(cuvs_cagra_itopk_size(0, 2000) == 2016, "auto handles maximum GUC k");
    ASSERT(cuvs_cagra_itopk_size(32, 10) == 32, "explicit tuning can use 32");
    ASSERT(cuvs_cagra_itopk_size(256, 10) == 256, "explicit tuning widens search");
    ASSERT(cuvs_cagra_itopk_size(64, 100) == 128,
           "actual k raises undersized tuning for tombstones or shard overfetch");

    CuvsBatchKey keys[] = {
        {.db_oid=1, .index_oid=10, .dim=8, .itopk_size=128, .search_width=1},
        {.db_oid=1, .index_oid=10, .dim=8, .itopk_size=256, .search_width=1},
        {.db_oid=1, .index_oid=10, .dim=8, .itopk_size=128, .search_width=2},
        {.db_oid=1, .index_oid=10, .dim=8, .itopk_size=128, .search_width=1},
        {.db_oid=1, .index_oid=10, .dim=8, .mode=1, .itopk_size=128},
        {.db_oid=1, .index_oid=10, .dim=8, .mode=1, .itopk_size=256},
    };
    int gid[6], ng = -1;
    cuvs_batch_group(keys, 6, gid, &ng);
    ASSERT(ng == 4, "CAGRA tuning splits groups, BF ignores CAGRA tuning");
    ASSERT(gid[0] != gid[1], "different itopk sizes never coalesce");
    ASSERT(gid[0] != gid[2], "different search widths never coalesce");
    ASSERT(gid[0] == gid[3], "identical CAGRA tuning coalesces");
    ASSERT(gid[4] == gid[5], "BF grouping is unchanged");
}

/* --gpu-devices: strict list (atoi() used to read "0-7" as 0 and pass "-1"). */
static void
test_gpu_devices_parse(void)
{
    int  ids[CUVS_MAX_GPUS];
    char err[192];
    struct { const char *v; const char *why; } bad[] = {
        {"", "empty"}, {"0-7", "is not a device id"}, {"-1", "is not a device id"},
        {"abc", "is not a device id"}, {",0", "is not a device id"}, {"0,,1", "is not a device id"},
        {" 0", "is not a device id"}, {"0 ", "is not a device id"}, {"+1", "is not a device id"},
        {"0,", "ends with a comma"}, {"0,0", "listed more than once"}, {"1,2,1", "listed more than once"},
        {"16", "above the largest supported id 15"}, {"99999999", "is not a device id"},
    };

    ASSERT(cuvs_parse_gpu_devices("0", ids, CUVS_MAX_GPUS, err, sizeof err) == 1 && ids[0] == 0,
           "--gpu-devices 0");
    ASSERT(cuvs_parse_gpu_devices("3,0,7", ids, CUVS_MAX_GPUS, err, sizeof err) == 3 &&
           ids[0] == 3 && ids[1] == 0 && ids[2] == 7, "--gpu-devices keeps the given order");
    ASSERT(cuvs_parse_gpu_devices("15", ids, CUVS_MAX_GPUS, err, sizeof err) == 1 && ids[0] == 15,
           "--gpu-devices largest id");
    ASSERT(cuvs_parse_gpu_devices("0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15", ids, CUVS_MAX_GPUS, err,
                                  sizeof err) == CUVS_MAX_GPUS && ids[15] == 15,
           "--gpu-devices sixteen ids");
    ASSERT(cuvs_parse_gpu_devices("0,1,2", ids, 2, err, sizeof err) == -1 &&
           strstr(err, "more than 2 devices") != NULL, "--gpu-devices more ids than max_ids");
    ASSERT(cuvs_parse_gpu_devices(NULL, ids, CUVS_MAX_GPUS, err, sizeof err) == -1 &&
           strstr(err, "empty") != NULL, "--gpu-devices NULL");
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
    {
        err[0] = '\0';
        int n = cuvs_parse_gpu_devices(bad[i].v, ids, CUVS_MAX_GPUS, err, sizeof err);
        if (n != -1 || strstr(err, bad[i].why) == NULL)
            fprintf(stderr, "  --gpu-devices \"%s\": n=%d err=\"%s\" (want \"%s\")\n", bad[i].v, n, err, bad[i].why);
        ASSERT(n == -1 && strstr(err, bad[i].why) != NULL, "--gpu-devices refuses a malformed list");
    }
}

/* The daemon reports why a GPU search failed in a 128-byte field: the reason of a RAFT CUDA error must survive.
 * The input is the message seen on the 8x A100 host (2026-12-01, cuVS 26.04). */
static void
test_condense_search_error(void)
{
    char out[128];
    const char *raft = "CUDA error encountered at: file=/tmp/conda-bld-output/bld/rattler-build_libcuvs-headers/work/"
                       "cpp/src/neighbors/detail/cagra/search_multi_cta.cuh line=241: call='cudaPeekAtLastError()', "
                       "Reason=cudaErrorInvalidValue:invalid argument\nObtained 10 stack frames\n#1 in libcuvs.so";
    cuvs_condense_search_error(raft, out, sizeof out);
    ASSERT(strcmp(out, "cudaErrorInvalidValue:invalid argument at search_multi_cta.cuh:241") == 0,
           "a RAFT CUDA error keeps its reason, file and line");
    cuvs_condense_search_error("std::bad_alloc: out_of_memory: CUDA error (failed to allocate 614400000 bytes)",
                               out, sizeof out);
    ASSERT(strcmp(out, "std::bad_alloc: out_of_memory: CUDA error (failed to allocate 614400000 bytes)") == 0,
           "other text is kept as is");
    cuvs_condense_search_error("file= line= Reason=x", out, 8);
    ASSERT(strlen(out) <= 7, "output is bounded by outlen");
    cuvs_condense_search_error(NULL, out, sizeof out);
    ASSERT(out[0] == '\0', "NULL gives an empty reason");
}

static void
test_rmm_pool_size(void)
{
    uint32_t mb = 123;
    ASSERT(CUVS_OP_BUILD_HNSW_FILE != CUVS_OP_SERVER_SETTINGS, "HNSW build and RMM settings opcodes differ");
    ASSERT(CUVS_OP_BUILD_HNSW_FILE != CUVS_OP_RMM_POOL_STATUS, "HNSW build and RMM status opcodes differ");
    ASSERT(CUVS_OP_SERVER_SETTINGS != CUVS_OP_RMM_POOL_STATUS, "RMM settings and status opcodes differ");
    ASSERT(cuvs_parse_rmm_pool_mb("0", &mb) == 0 && mb == 0, "zero disables RMM pool");
    ASSERT(cuvs_parse_rmm_pool_mb("1024", &mb) == 0 && mb == 1024, "pool size in MiB");
    ASSERT(cuvs_parse_rmm_pool_mb("-1", &mb) != 0, "negative pool size rejected");
    ASSERT(cuvs_parse_rmm_pool_mb("+1", &mb) != 0, "signed pool size rejected");
    ASSERT(cuvs_parse_rmm_pool_mb("1GiB", &mb) != 0, "suffix rejected");
    ASSERT(cuvs_parse_rmm_pool_mb("", &mb) != 0, "empty pool size rejected");
    ASSERT(cuvs_parse_rmm_pool_mb("2147483648", &mb) != 0, "GUC integer overflow rejected");
    ASSERT(cuvs_parse_rmm_pool_mb("184467440737095516160", &mb) != 0,
           "conversion overflow rejected");

    ASSERT(cuvs_parse_rmm_pool_percent("50", &mb) == 0 && mb == 50,
           "pool quota percent");
    ASSERT(cuvs_parse_rmm_pool_percent("1", &mb) == 0 && mb == 1,
           "minimum quota percent");
    ASSERT(cuvs_parse_rmm_pool_percent("100", &mb) == 0 && mb == 100,
           "maximum quota percent");
    ASSERT(cuvs_parse_rmm_pool_percent("0", &mb) != 0, "zero quota rejected");
    ASSERT(cuvs_parse_rmm_pool_percent("101", &mb) != 0, "oversized quota rejected");
    ASSERT(cuvs_parse_rmm_pool_percent("50%", &mb) != 0, "percent suffix rejected");
    ASSERT(cuvs_parse_rmm_pool_percent("-1", &mb) != 0, "negative quota rejected");

    ASSERT(cuvs_rmm_pool_max_bytes(8192, 50) == 4096, "half-device quota");
    ASSERT(cuvs_rmm_pool_max_bytes(1025, 50) == 512, "quota rounds down to 256B");
    ASSERT(cuvs_rmm_pool_max_bytes(SIZE_MAX, 100) == SIZE_MAX - 255,
           "quota multiplication does not overflow");
    ASSERT(cuvs_rmm_pool_max_bytes(SIZE_MAX, 50) == ((SIZE_MAX / 2) & ~(size_t)255),
           "half-device calculation does not overflow");
    ASSERT(cuvs_rmm_pool_max_bytes(8192, 0) == 0, "invalid zero percentage");
    ASSERT(cuvs_rmm_pool_max_bytes(8192, 101) == 0, "invalid large percentage");

    ASSERT(cuvs_rmm_pool_headroom(100, 50, 0, 0, 0) == 150,
           "disabled pool keeps physical plus async headroom");
    ASSERT(cuvs_rmm_pool_headroom(SIZE_MAX - 5, 10, 0, 0, 0) == SIZE_MAX,
           "physical headroom sum saturates");
    ASSERT(cuvs_rmm_pool_headroom(100, 0, 1000, 800, 500) == 400,
           "reuse plus physically available growth");
    ASSERT(cuvs_rmm_pool_headroom(9000, 0, 1000, 800, 500) == 500,
           "abundant physical memory cannot bypass quota");
    ASSERT(cuvs_rmm_pool_headroom(0, 100, 1000, 800, 500) == 400,
           "async cache reclaim contributes to growth");
    ASSERT(cuvs_rmm_pool_headroom(0, 0, 1000, 1000, 100) == 900,
           "a full reservation remains reusable");
    ASSERT(cuvs_rmm_pool_headroom(9000, 0, 1000, 1000, 1000) == 0,
           "fully used quota has no admission headroom");
    ASSERT(cuvs_rmm_pool_headroom(9000, 0, 1000, 800, 900) == 0,
           "inconsistent counters fail closed");
    ASSERT(cuvs_rmm_pool_headroom(9000, 0, 1000, 1100, 500) == 0,
           "transient over-quota reservation fails closed");
    ASSERT(cuvs_rmm_pool_headroom(SIZE_MAX, 100, SIZE_MAX, SIZE_MAX - 128, 0) == SIZE_MAX,
           "reusable plus growth stays within quota without overflow");
}

/* ---- BF micro-batch grouping (Phase 3L-9) ---- */
static void
test_bf_batch_group(void)
{
    /* 5 requests, 2 distinct keys (A and B) interleaved: A B A A B. */
    CuvsBatchKey keys[5] = {
        {1, 10, 0, 8},   /* A */
        {1, 20, 0, 8},   /* B */
        {1, 10, 0, 8},   /* A */
        {1, 10, 0, 8},   /* A */
        {1, 20, 0, 8},   /* B */
    };
    int gid[5];
    int ng = -1;
    cuvs_batch_group(keys, 5, gid, &ng);
    ASSERT(ng == 2, "two distinct keys -> 2 groups");
    ASSERT(gid[0] == 0, "req0 (A) -> first-seen group 0");
    ASSERT(gid[1] == 1, "req1 (B) -> first-seen group 1");
    ASSERT(gid[2] == 0 && gid[3] == 0, "later A's share group 0");
    ASSERT(gid[4] == 1, "later B shares group 1");
    ASSERT(gid[0] != gid[1], "A and B are different groups");

    /* precision distinguishes groups (same db/index/dim, different precision). */
    {
        CuvsBatchKey kp[2] = { {1, 10, 0, 8}, {1, 10, 1, 8} };
        int g[2], n = -1;
        cuvs_batch_group(kp, 2, g, &n);
        ASSERT(n == 2 && g[0] != g[1], "precision distinguishes groups");
    }
    /* dim distinguishes groups. */
    {
        CuvsBatchKey kd[2] = { {1, 10, 0, 8}, {1, 10, 0, 16} };
        int g[2], n = -1;
        cuvs_batch_group(kd, 2, g, &n);
        ASSERT(n == 2 && g[0] != g[1], "dim distinguishes groups");
    }
    /* index_oid distinguishes groups. */
    {
        CuvsBatchKey ki[2] = { {1, 10, 0, 8}, {1, 11, 0, 8} };
        int g[2], n = -1;
        cuvs_batch_group(ki, 2, g, &n);
        ASSERT(n == 2 && g[0] != g[1], "index_oid distinguishes groups");
    }
    /* #160: mode distinguishes groups — the same index queried as cagra and as
     * brute_force needs two different kernels, so they must never coalesce. */
    {
        CuvsBatchKey km[2] = { {1, 10, 0, 8, 0}, {1, 10, 0, 8, 1} };
        int g[2], n = -1;
        cuvs_batch_group(km, 2, g, &n);
        ASSERT(n == 2 && g[0] != g[1], "mode distinguishes groups");
    }
    /* A 4-field positional key means mode=0 (cagra); two of them still group. */
    {
        CuvsBatchKey kz[2] = { {1, 10, 0, 8}, {1, 10, 0, 8, 0} };
        CuvsBatchKey kc[3] = { {1, 10, 0, 8},
                               {1, 10, 0, 8, .delta_search_mode = CUVS_DELTA_SEARCH_CPU},
                               {1, 10, 0, 8, .delta_search_mode = CUVS_DELTA_SEARCH_GPU} };
        int gc[3], nc;
        cuvs_batch_group(kc, 3, gc, &nc);
        ASSERT(nc == 3, "cagra delta modes have distinct merge and retry policies");
        int g[2], n = -1;
        cuvs_batch_group(kz, 2, g, &n);
        ASSERT(n == 1, "omitted mode defaults to 0 and still groups");
    }
    /* single request -> one group. */
    {
        CuvsBatchKey k1[1] = { {1, 10, 0, 8} };
        int g[1], n = -1;
        cuvs_batch_group(k1, 1, g, &n);
        ASSERT(n == 1 && g[0] == 0, "single request -> one group");
    }
    /* all identical -> one group, every id 0. */
    {
        CuvsBatchKey ks[4] = { {2,5,1,16}, {2,5,1,16}, {2,5,1,16}, {2,5,1,16} };
        int g[4], n = -1;
        cuvs_batch_group(ks, 4, g, &n);
        ASSERT(n == 1 && g[0]==0 && g[1]==0 && g[2]==0 && g[3]==0,
               "all identical -> single group");
    }
}

/* Build a coherent 3-shard manifest covering [0,100): 40 + 35 + 25. */
static void
make_good_shards(CuvsShardRecord recs[3], uint32_t dim, uint32_t metric)
{
    int64_t sizes[3] = { 40, 35, 25 };
    int64_t off = 0;
    for (uint32_t i = 0; i < 3; i++)
    {
        recs[i].shard_id      = i;
        recs[i].gpu_device_id = i % 2;
        recs[i].tid_offset    = off;
        recs[i].n_vecs        = sizes[i];
        recs[i].dim           = dim;
        recs[i].metric        = metric;
        recs[i].artifact_crc32 = 0xA5A50000u + i;
        recs[i].reserved      = 0;
        off += sizes[i];
    }
}

static void
test_shards_roundtrip(void)
{
    const uint32_t dim = 128, metric = CUVS_METRIC_L2;
    const int64_t  n = 100;
    CuvsShardRecord recs[3];
    make_good_shards(recs, dim, metric);

    FILE *f = tmpfile();
    ASSERT(f != NULL, "shards tmpfile open");
    ASSERT(cuvs_shards_write(f, 3, n, dim, metric, 0xDEADBEEFu, recs) == 0,
           "shards_write ok");
    rewind(f);

    CuvsShardsHeader hdr;
    CuvsShardRecord *out = NULL;
    ASSERT(cuvs_shards_read(f, &hdr, &out) == 0, "shards_read ok");
    ASSERT(hdr.magic == CUVS_SHARDS_MAGIC, "rt shards magic");
    ASSERT(hdr.version == CUVS_SHARDS_VERSION, "rt shards version");
    ASSERT(hdr.shard_count == 3, "rt shard_count");
    ASSERT(hdr.base_tids_crc32 == 0xDEADBEEFu, "rt base generation token");
    ASSERT(hdr.n_vecs == n, "rt n_vecs");
    ASSERT(hdr.dim == dim, "rt dim");
    ASSERT(hdr.metric == metric, "rt metric");
    ASSERT(hdr.reserved == 0, "rt shards reserved zero");
    if (out)
    {
        ASSERT(out[1].tid_offset == 40, "rt shard1 offset");
        ASSERT(out[2].tid_offset == 75, "rt shard2 offset");
        ASSERT(out[2].n_vecs == 25, "rt shard2 n_vecs");
        ASSERT(memcmp(out, recs, sizeof(recs)) == 0, "rt shard records identity");
        free(out);
    }
    fclose(f);
}

static void
test_shards_rejections(void)
{
    const uint32_t dim = 16, metric = CUVS_METRIC_L2;
    const int64_t  n = 100;
    CuvsShardRecord recs[3];

    /* bad magic */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        rewind(f);
        uint32_t bad = 0xDEADBEEFu;
        fwrite(&bad, sizeof(bad), 1, f);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject bad magic");
        ASSERT(o == NULL, "bad magic leaves out NULL");
        fclose(f);
    }

    /* bad version */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        fseek(f, offsetof(CuvsShardsHeader, version), SEEK_SET);
        uint32_t badv = 999u;
        fwrite(&badv, sizeof(badv), 1, f);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject bad version");
        fclose(f);
    }

    /* shard_count == 0 */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        fseek(f, offsetof(CuvsShardsHeader, shard_count), SEEK_SET);
        uint32_t zero = 0;
        fwrite(&zero, sizeof(zero), 1, f);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject shard_count==0");
        fclose(f);
    }

    /* shard_count > MAX */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        fseek(f, offsetof(CuvsShardsHeader, shard_count), SEEK_SET);
        uint32_t huge = CUVS_SHARDS_MAX + 1;
        fwrite(&huge, sizeof(huge), 1, f);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject shard_count>MAX");
        fclose(f);
    }

    /* corrupted record body: flip a byte so body crc mismatches */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        fseek(f, sizeof(CuvsShardsHeader), SEEK_SET);  /* first record byte */
        unsigned char b;
        fread(&b, 1, 1, f);
        fseek(f, sizeof(CuvsShardsHeader), SEEK_SET);
        b ^= 0xFFu;
        fwrite(&b, 1, 1, f);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject body crc mismatch");
        ASSERT(o == NULL, "crc mismatch frees alloc");
        fclose(f);
    }

    /* semantic: non-contiguous offsets (gap) — body crc still valid */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        recs[1].tid_offset = 41;        /* should be 40 -> gap */
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject non-contiguous offset");
        ASSERT(o == NULL, "non-contiguous frees alloc");
        fclose(f);
    }

    /* semantic: per-shard n_vecs sum != header n_vecs */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        cuvs_shards_write(f, 3, n + 1, dim, metric, 0, recs);  /* sum=100, hdr=101 */
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject sum != header n_vecs");
        fclose(f);
    }

    /* semantic: out-of-order shard_id */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        recs[0].shard_id = 1; recs[1].shard_id = 0;  /* swapped ids, offsets stay */
        cuvs_shards_write(f, 3, n, dim, metric, 0, recs);
        rewind(f);
        CuvsShardsHeader h; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &h, &o) == -1, "reject out-of-order shard_id");
        fclose(f);
    }

    /* truncated record body: header claims 3 shards but only 1 present */
    {
        FILE *f = tmpfile();
        make_good_shards(recs, dim, metric);
        CuvsShardsHeader h;
        h.magic = CUVS_SHARDS_MAGIC; h.version = CUVS_SHARDS_VERSION;
        h.shard_count = 3; h.base_tids_crc32 = 0; h.n_vecs = n;
        h.dim = dim; h.metric = metric;
        h.body_crc32 = cuvs_crc32(recs, 3 * sizeof(CuvsShardRecord));
        h.reserved = 0;
        fwrite(&h, sizeof(h), 1, f);
        fwrite(recs, sizeof(CuvsShardRecord), 1, f);   /* short body */
        rewind(f);
        CuvsShardsHeader hr; CuvsShardRecord *o = NULL;
        ASSERT(cuvs_shards_read(f, &hr, &o) == -1, "reject truncated record body");
        ASSERT(o == NULL, "truncated body frees alloc");
        fclose(f);
    }
}

#ifdef CUVS_TEST_HOOKS
static void
test_fault_hook(void)
{
    unsetenv("CUVS_FAULT_DUMMY");
    ASSERT(cuvs_fault("CUVS_FAULT_DUMMY") == 0, "fault unset returns 0");
    setenv("CUVS_FAULT_DUMMY", "1", 1);
    ASSERT(cuvs_fault("CUVS_FAULT_DUMMY") == 1, "fault set returns 1");
    unsetenv("CUVS_FAULT_DUMMY");
}
#endif

/* Write a delta header + body into a tmpfile and assert validate accepts the
 * good case and rejects bad magic/version/reserved/dim and a truncated body. */
static void
test_delta_format(void)
{
    const uint32_t dim = 4, metric = CUVS_METRIC_L2, base_crc = 0xCAFEBABEu;
    const int64_t  n = 3;
    size_t rec = cuvs_delta_record_bytes(dim);

    ASSERT(rec == sizeof(uint64_t) + 4 * sizeof(float), "delta record bytes");
    ASSERT(sizeof(CuvsDeltaHeader) == 32, "delta header is 32 bytes");

    /* init + round-trip a header through a FILE*. */
    CuvsDeltaHeader h;
    cuvs_delta_header_init(&h, dim, metric, base_crc);
    h.n_rows = n;
    ASSERT(h.magic == CUVS_DELTA_MAGIC, "init magic");
    ASSERT(h.version == CUVS_DELTA_VERSION, "init version");
    ASSERT(h.reserved == 0, "init reserved zero");
    ASSERT(h.base_tids_crc32 == base_crc, "init generation token");

    FILE *f = tmpfile();
    ASSERT(f != NULL, "delta tmpfile open");
    fwrite(&h, sizeof(h), 1, f);
    /* n records of {tid, vec[dim]} — content does not matter for validate. */
    for (int64_t i = 0; i < n; i++)
    {
        uint64_t tid = cuvs_tid_encode((uint32_t) i, (uint16_t) i);
        float    vec[4] = { (float) i, 0.0f, 0.0f, 0.0f };
        fwrite(&tid, sizeof(tid), 1, f);
        fwrite(vec, sizeof(float), dim, f);
    }
    rewind(f);

    CuvsDeltaHeader hr;
    ASSERT(cuvs_delta_read_header(f, &hr) == 0, "delta read_header ok");
    ASSERT(hr.n_rows == n && hr.dim == dim, "delta header round-trip");
    ASSERT(cuvs_delta_validate(&hr, (int64_t) (n * (int64_t) rec)) == 0,
           "validate accepts exact body size");
    ASSERT(cuvs_delta_validate(&hr, (int64_t) (n * (int64_t) rec) - 1) == -1,
           "validate rejects truncated body");
    ASSERT(cuvs_delta_validate(&hr, (int64_t) (n * (int64_t) rec) + rec) == -1,
           "validate rejects oversized body");
    fclose(f);

    /* field rejections */
    CuvsDeltaHeader b;
    cuvs_delta_header_init(&b, dim, metric, base_crc); b.n_rows = n;
    b.magic = 0xDEADBEEFu;
    ASSERT(cuvs_delta_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject bad magic");
    cuvs_delta_header_init(&b, dim, metric, base_crc); b.n_rows = n;
    b.version = 99u;
    ASSERT(cuvs_delta_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject bad version");
    cuvs_delta_header_init(&b, dim, metric, base_crc); b.n_rows = n;
    b.reserved = 1u;
    ASSERT(cuvs_delta_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject reserved != 0");
    cuvs_delta_header_init(&b, 0, metric, base_crc); b.n_rows = n;
    ASSERT(cuvs_delta_validate(&b, 0) == -1, "reject dim 0");

    /* generation mismatch is a header-field comparison the caller makes; here
     * we just confirm the token survives a round-trip so the gate can compare. */
    ASSERT(hr.base_tids_crc32 == base_crc, "generation token preserved on read");
}

/* Mirror of test_delta_format for the .tombstone sidecar (Phase 3A-4): round-trip
 * a header through a FILE* and assert validate accepts the exact body and rejects
 * a truncated/oversized body, bad magic/version/reserved, and a negative entry
 * count. Records are fixed 16 bytes ({tid, delete_xid}); there is no dim field. */
static void
test_tombstone_format(void)
{
    const uint32_t base_crc = 0xFEEDFACEu;
    const int64_t  n   = 3;
    const size_t   rec = sizeof(CuvsTombstoneRecord);

    ASSERT(rec == 2 * sizeof(uint64_t), "tombstone record is 16 bytes");
    ASSERT(sizeof(CuvsTombstoneHeader) == 32, "tombstone header is 32 bytes");

    /* init + round-trip a header through a FILE*. */
    CuvsTombstoneHeader h;
    cuvs_tombstone_header_init(&h, base_crc);
    h.n_entries = n;
    ASSERT(h.magic == CUVS_TOMBSTONE_MAGIC, "init magic");
    ASSERT(h.version == CUVS_TOMBSTONE_VERSION, "init version");
    ASSERT(h.reserved == 0, "init reserved zero");
    ASSERT(h.base_tids_crc32 == base_crc, "init generation token");

    FILE *f = tmpfile();
    ASSERT(f != NULL, "tombstone tmpfile open");
    fwrite(&h, sizeof(h), 1, f);
    /* n records of {tid, delete_xid} — content does not matter for validate. */
    for (int64_t i = 0; i < n; i++)
    {
        CuvsTombstoneRecord r;
        r.tid        = cuvs_tid_encode((uint32_t) i, (uint16_t) i);
        r.delete_xid = (uint64_t) (1000 + i);
        fwrite(&r, sizeof(r), 1, f);
    }
    rewind(f);

    CuvsTombstoneHeader hr;
    ASSERT(cuvs_tombstone_read_header(f, &hr) == 0, "tombstone read_header ok");
    ASSERT(hr.n_entries == n, "tombstone header round-trip");
    ASSERT(cuvs_tombstone_validate(&hr, (int64_t) (n * (int64_t) rec)) == 0,
           "validate accepts exact body size");
    ASSERT(cuvs_tombstone_validate(&hr, (int64_t) (n * (int64_t) rec) - 1) == -1,
           "validate rejects truncated body");
    ASSERT(cuvs_tombstone_validate(&hr, (int64_t) (n * (int64_t) rec) + rec) == -1,
           "validate rejects oversized body");
    fclose(f);

    /* field rejections */
    CuvsTombstoneHeader b;
    cuvs_tombstone_header_init(&b, base_crc); b.n_entries = n;
    b.magic = 0xDEADBEEFu;
    ASSERT(cuvs_tombstone_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject bad magic");
    cuvs_tombstone_header_init(&b, base_crc); b.n_entries = n;
    b.version = 99u;
    ASSERT(cuvs_tombstone_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject bad version");
    cuvs_tombstone_header_init(&b, base_crc); b.n_entries = n;
    b.reserved = 1u;
    ASSERT(cuvs_tombstone_validate(&b, (int64_t)(n * (int64_t) rec)) == -1, "reject reserved != 0");
    cuvs_tombstone_header_init(&b, base_crc); b.n_entries = -1;
    ASSERT(cuvs_tombstone_validate(&b, 0) == -1, "reject negative n_entries");

    /* generation token survives a round-trip so the gate can compare it. */
    ASSERT(hr.base_tids_crc32 == base_crc, "generation token preserved on read");
}

/* The tombstone's bounds: the record word keeps the xid in its low 32 bits, a record without a bound
 * is applied to every position, and the bounds hold while the numbering is only appended to. */
static void
test_tombstone_bounds(void)
{
    uint64_t base[3] = {11, 12, 13}, grown[5] = {11, 12, 13, 12, 14}, compacted[3] = {11, 13, 12};
    CuvsTombstoneHeader h;
    CuvsTombstoneRecord r = {12, cuvs_tombstone_xid_word(0xfffffff0u, 4)};

    ASSERT((uint32_t) r.delete_xid == 0xfffffff0u, "bound: the xid is the low word");
    ASSERT(cuvs_tombstone_bound(&r) == 4, "bound: read back");
    r.delete_xid = 7;
    ASSERT(cuvs_tombstone_bound(&r) == INT64_MAX, "bound: none means every position");

    cuvs_tombstone_header_init(&h, cuvs_crc32(base, sizeof(base)));
    ASSERT(h.base_n_vecs == 0, "bound: init records no base");
    ASSERT(cuvs_tombstone_positions_hold(&h, compacted, 3) == 1, "bound: no base, applied by TID");
    h.base_n_vecs = 3;
    ASSERT(cuvs_tombstone_positions_hold(&h, base, 3) == 1, "bound: same numbering");
    ASSERT(cuvs_tombstone_positions_hold(&h, grown, 5) == 1, "bound: appended to");
    ASSERT(cuvs_tombstone_positions_hold(&h, compacted, 3) == 0, "bound: renumbered");
    ASSERT(cuvs_tombstone_positions_hold(&h, base, 2) == 0, "bound: shorter than its base");
}

/* A tombstone a compaction left behind: absorbed only when the .absorbed names the .tids on disk and no
 * journal row continues that .tids (a compaction that removed only unsaved rows saves the same .tids). */
static void
test_tombstone_absorbed(void)
{
    CuvsAbsorbed  a;
    unsigned char buf[sizeof(a) + 1];

    ASSERT(sizeof(CuvsAbsorbed) == 16, "absorbed: 16 bytes");
    ASSERT(cuvs_tombstone_absorbed(0u, 0x1111u, 0) == 0, "absorbed: no mark");
    ASSERT(cuvs_tombstone_absorbed(0u, 0u, 0) == 0, "absorbed: no mark, crc 0");
    ASSERT(cuvs_tombstone_absorbed(0x2222u, 0x2222u, 0) == 1, "absorbed: saved, file left behind");
    ASSERT(cuvs_tombstone_absorbed(0x2222u, 0x1111u, 0) == 0, "absorbed: the save did not happen");
    ASSERT(cuvs_tombstone_absorbed(0x2222u, 0x2222u, 1) == 0, "absorbed: same .tids, journal rows stand");

    cuvs_absorbed_init(&a, 0x2222u);
    memcpy(buf, &a, sizeof(a));
    ASSERT(cuvs_absorbed_tids_crc(buf, sizeof(a)) == 0x2222u, "absorbed: intact file read back");
    ASSERT(cuvs_absorbed_tids_crc(buf, sizeof(a) - 1) == 0, "absorbed: short file is no mark");
    ASSERT(cuvs_absorbed_tids_crc(buf, sizeof(a) + 1) == 0, "absorbed: long file is no mark");
    buf[8] ^= 1;
    ASSERT(cuvs_absorbed_tids_crc(buf, sizeof(a)) == 0, "absorbed: damaged crc is no mark");
    buf[8] ^= 1;
    buf[0] ^= 1;
    ASSERT(cuvs_absorbed_tids_crc(buf, sizeof(a)) == 0, "absorbed: bad magic is no mark");
}

/* The pair file: an intact one matches only the files it names. */
static void
test_pair_file(void)
{
    CuvsPair p, now;
    unsigned char buf[sizeof(CuvsPair) + 1];

    ASSERT(sizeof(CuvsPair) == 64, "pair is 64 bytes");
    ASSERT(CUVS_PAIR_MAGIC != CUVS_TIDS_MAGIC && CUVS_PAIR_MAGIC != CUVS_XLOG_MAGIC, "pair magic");
    cuvs_pair_init(&p, 400, 0xABCDu, 123456u, 1700000000, 123456789, 42u);
    memcpy(buf, &p, sizeof(p));
    cuvs_pair_init(&now, 400, 0xABCDu, 123456u, 1700000000, 123456789, 42u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 1, "pair: same files");
    ASSERT(cuvs_pair_matches(buf, sizeof(p) - 1, &now) == 0, "pair: short file");
    ASSERT(cuvs_pair_matches(buf, sizeof(p) + 1, &now) == 0, "pair: long file");
    cuvs_pair_init(&now, 403, 0xABCDu, 123456u, 1700000000, 123456789, 42u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: other n_vecs");
    cuvs_pair_init(&now, 400, 0xABCEu, 123456u, 1700000000, 123456789, 42u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: other .tids crc");
    cuvs_pair_init(&now, 400, 0xABCDu, 123457u, 1700000000, 123456789, 42u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: other .cagra size");
    cuvs_pair_init(&now, 400, 0xABCDu, 123456u, 1700000000, 123456788, 42u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: .cagra put back (mtime ns)");
    cuvs_pair_init(&now, 400, 0xABCDu, 123456u, 1700000000, 123456789, 43u);
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: other .cagra inode");
    cuvs_pair_init(&now, 400, 0xABCDu, 123456u, 1700000000, 123456789, 42u);
    buf[9] ^= 1;
    ASSERT(cuvs_pair_matches(buf, sizeof(p), &now) == 0, "pair: damaged");
}

/* Build a journal of n records (ids first..first+n-1, durable = durable[i]) after a header for the
 * .tids (base_n, crc). Returns the byte length. */
static size_t
xlog_make(unsigned char *buf, uint32_t dim, int64_t base_n, uint32_t crc, uint64_t first, int n,
          const uint64_t *durable)
{
    CuvsXlogHeader h;
    size_t         rb = cuvs_xlog_record_bytes(dim);
    float          v[4] = {1, 2, 3, 4};

    cuvs_xlog_header_init(&h, dim, CUVS_METRIC_L2, base_n, crc, 1234);
    memcpy(buf, &h, sizeof(h));
    for (int i = 0; i < n; i++)
        cuvs_xlog_record_encode(buf + sizeof(h) + (size_t) i * rb, dim, first + (uint64_t) i,
                                100 + (uint64_t) i, durable ? durable[i] : 0, v);
    return sizeof(h) + (size_t) n * rb;
}

/* The extend journal: a header for the .tids on disk, contiguous ids from its n_vecs, a torn tail
 * dropped, damage in the middle refused. */
static void
test_xlog_scan(void)
{
    unsigned char  buf[4096];
    const uint32_t dim = 4, crc = 0xABCD1234u;
    size_t         rb = cuvs_xlog_record_bytes(dim), len;
    CuvsXlogScan   xs;
    uint64_t       item, tid, dur;
    float          v[4];
    uint64_t       durable[4] = {0, 1, 2, 3};
    uint32_t       synced[2] = {3, 0};

    synced[1] = cuvs_crc32(&synced[0], sizeof(synced[0]));

    ASSERT(sizeof(CuvsXlogHeader) == 48, "xlog header is 48 bytes");
    ASSERT(CUVS_XLOG_MAGIC != CUVS_TIDS_MAGIC && CUVS_XLOG_MAGIC != CUVS_TOMBSTONE_MAGIC, "xlog magic");
    cuvs_xlog_scan(buf, 0, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_NONE, "xlog: empty file is no journal");

    len = xlog_make(buf, dim, 400, crc, 400, 3, NULL);
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_rows == 3 && xs.n_dropped == 0
           && xs.n_durable == 0 && xs.base_graph_inode == 1234,
           "xlog: three intact records can be replayed but none are confirmed durable");
    ASSERT(cuvs_xlog_record_decode(buf + sizeof(CuvsXlogHeader) + 2 * rb, dim, &item, &tid, &dur, v) == 0
           && item == 402 && tid == 102 && v[3] == 4, "xlog: record round-trip");

    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 403, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_OTHER, "xlog: a save absorbed it (n_vecs differs)");
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc + 1, &xs);
    ASSERT(xs.cls == CUVS_XLOG_OTHER, "xlog: another build's (crc differs)");
    cuvs_xlog_scan(buf, len, dim + 1, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_CORRUPT, "xlog: another dim");

    cuvs_xlog_scan(buf, len - 5, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_rows == 2 && xs.n_dropped == (int64_t) rb - 5,
           "xlog: a torn tail is dropped");
    buf[sizeof(CuvsXlogHeader) + 2 * rb + 30] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_rows == 2, "xlog: a damaged last record is a torn tail");

    memcpy(buf + offsetof(CuvsXlogHeader, synced_rows), synced, sizeof(synced));
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_CORRUPT && xs.n_rows == 0,
           "xlog: losing a confirmed last record must not look like a torn tail");
    buf[sizeof(CuvsXlogHeader) + 2 * rb + 30] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_durable == 3,
           "xlog: the count confirms the entire intact prefix");
    buf[offsetof(CuvsXlogHeader, synced_rows_crc)] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_durable == 0,
           "xlog: a torn count does not confirm tentative positions");

    len = xlog_make(buf, dim, 400, crc, 400, 4, durable);
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_durable == 3,
           "xlog: an intact record confirms a previously synced prefix");
    buf[sizeof(CuvsXlogHeader) + 1 * rb + 30] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_CORRUPT && xs.n_rows == 0, "xlog: damage in the middle");
    len = xlog_make(buf, dim, 400, crc, 400, 4, NULL);
    buf[sizeof(CuvsXlogHeader) + 1 * rb + 30] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_rows == 1,
           "xlog: damage no later record declares durable is a torn tail");

    len = xlog_make(buf, dim, 400, crc, 401, 2, NULL);
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_CORRUPT, "xlog: first row is not the .tids' next one");
    len = xlog_make(buf, dim, 400, crc, 400, 3, NULL);
    cuvs_xlog_record_encode(buf + sizeof(CuvsXlogHeader) + 2 * rb, dim, 405, 102, 0, v);
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_REPLAY && xs.n_rows == 2, "xlog: a gap ends the rows");
    buf[4] ^= 1;
    cuvs_xlog_scan(buf, len, dim, CUVS_METRIC_L2, 400, crc, &xs);
    ASSERT(xs.cls == CUVS_XLOG_CORRUPT, "xlog: damaged header");
}

/* A row in both the graph and .delta appears once, at its best rank. */
static void
test_first_unique_tids(void)
{
    typedef struct { float d; uint64_t tid; } Cand;
    Cand c[5] = {{0.1f, 7}, {0.2f, 9}, {0.3f, 7}, {0.4f, 5}, {0.5f, 9}};
    int  idx[5];
    int  n = cuvs_first_unique_tids(c, sizeof(Cand), offsetof(Cand, tid), 5, 5, idx);

    ASSERT(n == 3 && idx[0] == 0 && idx[1] == 1 && idx[2] == 3, "unique tids: first copies kept");
    n = cuvs_first_unique_tids(c, sizeof(Cand), offsetof(Cand, tid), 5, 2, idx);
    ASSERT(n == 2 && idx[1] == 1, "unique tids: at most k");
    ASSERT(cuvs_first_unique_tids(c, sizeof(c[0]), 8, 0, 3, idx) == 0, "unique tids: empty list");
}

static void
test_lat_histogram(void)
{
    /* Bucket boundaries: 0->0, [2^(k-1),2^k)->k. */
    ASSERT(cuvs_lat_bucket_index(0) == 0, "bucket 0 us -> 0");
    ASSERT(cuvs_lat_bucket_index(1) == 1, "bucket 1 us -> 1");
    ASSERT(cuvs_lat_bucket_index(2) == 2, "bucket 2 us -> 2");
    ASSERT(cuvs_lat_bucket_index(3) == 2, "bucket 3 us -> 2 ([2,4))");
    ASSERT(cuvs_lat_bucket_index(4) == 3, "bucket 4 us -> 3");
    ASSERT(cuvs_lat_bucket_index(1000) == 10, "bucket 1000 us -> 10 ([512,1024))");
    /* Huge latency clamps to the last bucket, never overruns the array. */
    ASSERT(cuvs_lat_bucket_index(0xFFFFFFFFu) == CUVS_LAT_BUCKETS - 1,
           "bucket UINT32_MAX clamps to last");

    uint32_t hist[CUVS_LAT_BUCKETS];

    /* Empty histogram -> 0 for every quantile. */
    memset(hist, 0, sizeof(hist));
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.50) == 0, "empty p50 -> 0");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.99) == 0, "empty p99 -> 0");

    /* Single sample in bucket 5 -> upper edge 2^5 = 32. */
    memset(hist, 0, sizeof(hist));
    hist[5] = 1;
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.50) == 32u, "single p50 -> 32");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.99) == 32u, "single p99 -> 32");

    /* 100 samples all in bucket 10 -> every quantile is the bucket upper (1024). */
    memset(hist, 0, sizeof(hist));
    hist[10] = 100;
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.50) == 1024u, "uniform p50 -> 1024");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.95) == 1024u, "uniform p95 -> 1024");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.99) == 1024u, "uniform p99 -> 1024");

    /* Skewed: 90 fast (bucket 3 -> 8us), 10 slow (bucket 10 -> 1024us).
     * p50 falls in the fast bulk; p95/p99 cross into the slow tail. */
    memset(hist, 0, sizeof(hist));
    hist[3] = 90;
    hist[10] = 10;
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.50) == 8u, "skewed p50 -> 8");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.95) == 1024u, "skewed p95 -> 1024 (tail)");
    ASSERT(cuvs_lat_percentile(hist, CUVS_LAT_BUCKETS, 0.99) == 1024u, "skewed p99 -> 1024 (tail)");
}

/* #89 item 1: frame-level regression guard for the fail-closed filter
 * refusal (ADR-063). A request naming a TID whitelist (n_filter_tids > 0)
 * whose whitelist is unavailable must refuse, never fall through to
 * unfiltered rows. */
static void
test_filter_refusal(void)
{
    ASSERT(cuvs_filter_frame_refuses(0, false) == false,
           "no filter requested, unavailable -> no refusal");
    ASSERT(cuvs_filter_frame_refuses(0, true) == false,
           "no filter requested, available -> no refusal");
    ASSERT(cuvs_filter_frame_refuses(5, false) == true,
           "filter requested but unavailable -> fail closed");
    ASSERT(cuvs_filter_frame_refuses(5, true) == false,
           "filter requested and available -> no refusal");
}

static void
test_metric_from_opclass(void)
{
    ASSERT(cuvs_metric_from_opclass_name("vector_l2_ops")     == CUVS_METRIC_L2,     "l2 opclass -> L2");
    ASSERT(cuvs_metric_from_opclass_name("vector_cosine_ops") == CUVS_METRIC_COSINE, "cosine opclass -> COSINE");
    ASSERT(cuvs_metric_from_opclass_name("vector_ip_ops")     == CUVS_METRIC_IP,     "ip opclass -> IP");
    ASSERT(cuvs_metric_from_opclass_name("bogus_ops")         == -1, "unknown opclass -> -1");
    ASSERT(cuvs_metric_from_opclass_name("")                  == -1, "empty opclass -> -1");
    ASSERT(cuvs_metric_from_opclass_name(NULL)                == -1, "NULL opclass -> -1");
    /* status string for the new metric-mismatch code. */
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_METRIC_MISMATCH), "metric_mismatch") == 0,
           "status_str METRIC_MISMATCH");
}

static void
test_auto_shard_count(void)
{
    /* dim 16 => 16*sizeof(float) + 16*4 = 128 bytes/vector (mirrors
     * estimate_vram_bytes). needed(1000,16) = 128000 bytes. */
    const size_t GB = (size_t) 1 << 30;

    /* Fits one GPU -> unsharded. */
    ASSERT(cuvs_auto_shard_count(1000, 16, GB, 4, 256) == 1, "fits one GPU -> 1");
    /* Unlimited/unknown budget -> never auto-shard. */
    ASSERT(cuvs_auto_shard_count(1000000, 16, 0, 4, 256) == 1, "budget 0 -> 1");
    /* Degenerate inputs -> 1 (treat as unsharded, don't crash). */
    ASSERT(cuvs_auto_shard_count(0, 16, GB, 4, 256) == 1, "0 vecs -> 1");
    ASSERT(cuvs_auto_shard_count(1000, 0, GB, 4, 256) == 1, "0 dim -> 1");
    ASSERT(cuvs_auto_shard_count(1000, 16, GB, 0, 256) == 1, "0 gpus -> 1");

    /* Over single-GPU budget -> split. */
    ASSERT(cuvs_auto_shard_count(1000, 16, 64000, 4, 256) == 2, "needs 2 shards");
    ASSERT(cuvs_auto_shard_count(1000, 16, 32000, 4, 256) == 4, "needs 4 shards, 4 gpus -> 4");
    ASSERT(cuvs_auto_shard_count(1000, 16, 32000, 8, 256) == 4, "needs 4, 8 gpus -> 4");
    /* Not enough GPUs to fit -> fail closed (0). */
    ASSERT(cuvs_auto_shard_count(1000, 16, 32000, 2, 256) == 0, "needs 4 but 2 gpus -> 0");

    /* max_shards cap below requirement -> fail closed; generous cap -> full split. */
    ASSERT(cuvs_auto_shard_count(1000, 16, 1000, 256, 4)   == 0,   "needs 128 but max 4 -> 0");
    ASSERT(cuvs_auto_shard_count(1000, 16, 1000, 256, 256) == 128, "needs 128, cap 256 -> 128");

    /* >=2 vectors/shard floor: a 2-vec corpus can't split, so an unmeetable
     * budget fails closed rather than producing 1-vector shards. */
    ASSERT(cuvs_auto_shard_count(2, 16, 100, 4, 256) == 0, "2 vecs cannot split -> 0");
}

/* ADR-059: cuvs_vectors_write_multi must produce byte-identical output to
 * cuvs_vectors_write over the logically concatenated corpus — this is the
 * sidecar half of the multi-partial build correctness invariant (the GPU build
 * half is the VM self-NN single==parallel check). */
static void
test_vectors_write_multi(void)
{
    const uint32_t dim = 4, metric = CUVS_METRIC_L2, gen = 0xABCD1234u;
    /* 6 vectors, row-major. */
    float vecs[6 * 4] = {
        1,0,0,0,   0,1,0,0,   0,0,1,0,
        0,0,0,1,   2,2,2,2,   3,1,4,1,
    };

    /* (1) [2,1,3] partitioning == single 6-vec corpus, byte-for-byte. */
    {
        const int64_t n_each[3] = { 2, 1, 3 };
        const float  *parts[3]  = { &vecs[0], &vecs[2 * 4], &vecs[3 * 4] };
        unsigned char *bs = NULL, *bm = NULL;
        long ns = 0, nm = 0;
        FILE *f;

        f = tmpfile(); ASSERT(f != NULL, "wm: single tmpfile");
        ASSERT(cuvs_vectors_write(f, 6, dim, metric, gen, vecs) == 0, "wm: single write");
        fflush(f); ns = ftell(f); rewind(f);
        bs = malloc(ns); ASSERT(fread(bs, 1, ns, f) == (size_t)ns, "wm: single readback"); fclose(f);

        f = tmpfile(); ASSERT(f != NULL, "wm: multi tmpfile");
        ASSERT(cuvs_vectors_write_multi(f, n_each, 3, dim, metric, gen, parts) == 0, "wm: multi write");
        fflush(f); nm = ftell(f); rewind(f);
        bm = malloc(nm); ASSERT(fread(bm, 1, nm, f) == (size_t)nm, "wm: multi readback"); fclose(f);

        ASSERT(ns == nm, "wm: same byte length");
        if (bs && bm && ns == nm)
            ASSERT(memcmp(bs, bm, ns) == 0, "wm: multi-partition == single corpus (byte-identical)");
        free(bs); free(bm);
    }

    /* (2) empty partition (n_each==0, ptr may be NULL) is skipped: [2,0,4] == single 6. */
    {
        const int64_t n_each[3] = { 2, 0, 4 };
        const float  *parts[3]  = { &vecs[0], NULL, &vecs[2 * 4] };
        unsigned char *bm = NULL, *bs = NULL;
        long nm = 0, ns = 0;
        FILE *f;

        f = tmpfile(); ASSERT(f != NULL, "wm: empty-part tmpfile");
        ASSERT(cuvs_vectors_write_multi(f, n_each, 3, dim, metric, gen, parts) == 0, "wm: empty-part write");
        fflush(f); nm = ftell(f); rewind(f);
        bm = malloc(nm); ASSERT(fread(bm, 1, nm, f) == (size_t)nm, "wm: empty-part readback"); fclose(f);

        f = tmpfile(); cuvs_vectors_write(f, 6, dim, metric, gen, vecs);
        fflush(f); ns = ftell(f); rewind(f);
        bs = malloc(ns); ASSERT(fread(bs, 1, ns, f) == (size_t)ns, "wm: ref readback"); fclose(f);

        ASSERT(nm == ns && bm && bs && memcmp(bm, bs, nm) == 0, "wm: empty partition skipped == single");
        free(bm); free(bs);
    }

    /* (3) a multi-written file reads back with body == concatenation. */
    {
        const int64_t n_each[2] = { 4, 2 };
        const float  *parts[2]  = { &vecs[0], &vecs[4 * 4] };
        CuvsVectorsHeader h;
        float *o = NULL;
        FILE *f = tmpfile();
        cuvs_vectors_write_multi(f, n_each, 2, dim, metric, gen, parts);
        rewind(f);
        ASSERT(cuvs_vectors_read(f, &h, &o) == 0, "wm: read multi-written ok");
        ASSERT(h.n_vecs == 6, "wm: read n_vecs == 6");
        if (o) { ASSERT(memcmp(o, vecs, sizeof(vecs)) == 0, "wm: read body == concatenation"); free(o); }
        fclose(f);
    }
}

/* M-25: the auto build cap is a fraction of the memory the backend may still use, which a cgroup v2 limit bounds (a
 * container's /proc/meminfo shows the host's). Fake tree under /tmp. */
static void
cap_put(const char *root, const char *rel, const char *text)
{
    char path[512], dir[512];
    FILE *f;
    snprintf(path, sizeof(path), "%s%s", root, rel);
    snprintf(dir, sizeof(dir), "%s", path);
    for (char *q = dir + strlen(root) + 1; *q; q++)
        if (*q == '/') { *q = '\0'; mkdir(dir, 0700); *q = '/'; }
    f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

static void
cap_rm_tree(const char *root)
{
    char cmd[600];
    if (strstr(root, "pgcuvs-cap-") == NULL) return;   /* only the tree this test made */
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0) fprintf(stderr, "test_build_cap_cgroup: could not remove %s\n", root);
}

#define CAP(r) cuvs_build_cap_auto_at(&p, 0.5, 1, basis, sizeof(basis), &fb)
static void
test_build_cap_cgroup(void)
{
    char root[512], meminfo[600], cg[600], cgroot[600], basis[400];
    int  fb = -1;
    const char *tmp = getenv("TMPDIR");
    CuvsHostMemPaths p = {meminfo, cg, cgroot};
    snprintf(root, sizeof(root), "%s/pgcuvs-cap-%d", (tmp && tmp[0]) ? tmp : "/tmp", (int) getpid());
    mkdir(root, 0700);
    snprintf(meminfo, sizeof(meminfo), "%s/proc/meminfo", root);
    snprintf(cg, sizeof(cg), "%s/proc/self/cgroup", root);
    snprintf(cgroot, sizeof(cgroot), "%s/sys/fs/cgroup", root);
    cap_put(root, "/proc/meminfo", "MemTotal: 16000000 kB\nMemAvailable: 8000000 kB\n");
    cap_put(root, "/proc/self/cgroup", "0::/\n");
    cap_put(root, "/sys/fs/cgroup/memory.max", "1000000000\n");
    cap_put(root, "/sys/fs/cgroup/memory.current", "200000000\n");
    ASSERT(CAP(1) == 400000000u && fb == 0, "cap: half of what the cgroup leaves, not of MemAvailable");
    ASSERT(strstr(basis, "cgroup v2") != NULL, "cap: the basis names the cgroup limit");
    /* the HNSW route budget is not bounded by the backend's cgroup (the daemon bounds its own memory) */
    ASSERT(cuvs_build_cap_auto_at(&p, 0.5, 0, basis, sizeof(basis), &fb) == (size_t) 8000000 * 1024 / 2 && fb == 0,
           "cap: not bound by the cgroup -> MemAvailable, no fallback");
    /* what current holds that the kernel reclaims before the limit is room: the file LRU, active and inactive (a
     * table read twice is active), and the reclaimable slab, less dirty and writeback pages; shmem is not in it */
    cap_put(root, "/sys/fs/cgroup/memory.current", "900000000\n");
    cap_put(root, "/sys/fs/cgroup/memory.stat", "anon 300000000\nfile 600000000\ninactive_file 500000000\n");
    ASSERT(CAP(1) == 300000000u, "cap: inactive page cache counts as room");
    cap_put(root, "/sys/fs/cgroup/memory.stat",
            "anon 100000000\nfile 800000000\nshmem 50000000\nactive_file 600000000\ninactive_file 150000000\n"
            "slab_reclaimable 60000000\nfile_dirty 10000000\nfile_writeback 0\n");
    /* reclaimable = 600 + 150 + 60 - 10 = 800 MB; current - 800 = 100; left 900; half 450 */
    ASSERT(CAP(1) == 450000000u, "cap: active page cache and reclaimable slab count, dirty pages do not");
    cap_put(root, "/sys/fs/cgroup/memory.stat", "inactive_file 950000000\n");
    ASSERT(CAP(1) == 500000000u, "cap: reclaimable above current is clamped");
    cap_put(root, "/sys/fs/cgroup/memory.stat", "anon 1\n");
    cap_put(root, "/sys/fs/cgroup/memory.current", "200000000\n");
    cap_put(root, "/sys/fs/cgroup/memory.max", "max\n");
    ASSERT(CAP(1) == (size_t) 8000000 * 1024 / 2 && fb == 0, "cap: no cgroup limit -> MemAvailable");
    cap_put(root, "/sys/fs/cgroup/memory.max", "100000000\n");
    ASSERT(CAP(1) == 1, "cap: a cgroup at its limit leaves room for nothing (not 0 = no cap)");
    /* an ancestor's limit binds, with its own reclaimable cache */
    cap_put(root, "/proc/self/cgroup", "0::/a/b\n");
    cap_put(root, "/sys/fs/cgroup/a/b/memory.max", "max\n");
    cap_put(root, "/sys/fs/cgroup/a/memory.max", "2000000000\n");
    cap_put(root, "/sys/fs/cgroup/a/memory.current", "1900000000\n");
    cap_put(root, "/sys/fs/cgroup/a/memory.stat", "active_file 800000000\ninactive_file 100000000\n");
    cap_put(root, "/sys/fs/cgroup/memory.max", "max\n");
    ASSERT(CAP(1) == 500000000u, "cap: an ancestor's limit less its reclaimable cache binds");
    cap_put(root, "/proc/self/cgroup", "12:cpu,memory:/x\n0::/\n");
    ASSERT(CAP(1) == (size_t) 8000000 * 1024 / 2 && fb == 1 && strstr(basis, "cgroup v1") != NULL,
           "cap: an unreadable (v1) cgroup limit -> MemAvailable, as before, and the basis says why");
    cap_put(root, "/proc/meminfo", "MemTotal: 16000000 kB\n");
    ASSERT(CAP(1) == 0, "cap: nothing readable -> 0 (no cap), as before");
    cap_rm_tree(root);
}
#undef CAP

/* A CAGRA search runs the multi-CTA kernel unless itopk_size <= 512 and there are at least twice as many queries as
 * SMs (cuVS search_plan.cuh); that kernel keeps 32 + graph_degree candidates, rounded up to 32, in a buffer of 256. */
static void
test_cagra_graph_degree_policy(void)
{
    const int sm = 108;   /* A100 */
    ASSERT(CUVS_CAGRA_MULTI_CTA_MAX_GRAPH_DEGREE == 224, "graph degree: 32 + 224 fills the 256 buffer");
    ASSERT(cuvs_cagra_degree_searchable(224, 64, 1, sm), "graph degree: 224, one query");
    ASSERT(!cuvs_cagra_degree_searchable(225, 64, 1, sm), "graph degree: 225, one query (multi-CTA)");
    ASSERT(!cuvs_cagra_degree_searchable(512, 64, 1, sm), "graph degree: 512, one query");
    ASSERT(!cuvs_cagra_degree_searchable(256, 64, 215, sm), "graph degree: 256, 215 queries (multi-CTA)");
    ASSERT(cuvs_cagra_degree_searchable(256, 64, 216, sm), "graph degree: 256, 216 queries (single-CTA)");
    ASSERT(cuvs_cagra_degree_searchable(512, 512, 216, sm), "graph degree: 512, itopk 512, 216 queries (single-CTA)");
    ASSERT(!cuvs_cagra_degree_searchable(256, 544, 216, sm), "graph degree: 256, itopk 544 (multi-CTA)");
    ASSERT(cuvs_cagra_degree_searchable(64, 4096, 1, sm), "graph degree: 64 is searchable by any search");
    /* the SM count not known: one query is multi-CTA on any GPU, a batch is left to cuVS (no refusal by a guess) */
    ASSERT(!cuvs_cagra_degree_searchable(256, 64, 1, 0), "graph degree: no SM count, one query is still multi-CTA");
    ASSERT(cuvs_cagra_degree_searchable(256, 64, 1u << 20, 0), "graph degree: no SM count, a batch is not refused by a guess");
    ASSERT(!cuvs_cagra_degree_searchable(256, 544, 1u << 20, 0), "graph degree: no SM count, itopk 544 is multi-CTA");
    ASSERT(strcmp(cuvs_status_str(CUVS_STATUS_GRAPH_DEGREE), "graph_degree") == 0, "status_str GRAPH_DEGREE");
    cuvs_circuit_reset_all();
    cuvs_circuit_record_status(77, 1, CUVS_STATUS_GRAPH_DEGREE);
    /* Counted, as main counted the cuVS exception it replaces: new plans of this index go to the CPU. A wide graph does
     * not narrow by waiting, so the breaker is permanent (no TTL probe that would fail again). */
    ASSERT(cuvs_circuit_is_open(77) == 1, "GRAPH_DEGREE opens the breaker, so new plans use the CPU");
    ASSERT(cuvs_circuit_reason_is_transient(CUVS_STATUS_GRAPH_DEGREE, CUVS_ADMISSION_NONE) == 0,
           "GRAPH_DEGREE is permanent: waiting does not narrow the graph");
    cuvs_circuit_reset_all();
}

static void
test_batch_chunking(void)
{
    ASSERT(cuvs_batch_chunk_count(0, 1024) == 0, "chunk count: nq=0 -> 0");
    ASSERT(cuvs_batch_chunk_count(10, 0) == 0, "chunk count: max_chunk=0 -> 0");
    ASSERT(cuvs_batch_chunk_size(10, 2, -1) == 0, "chunk size: negative index -> 0");
    ASSERT(cuvs_batch_chunk_size(10, 2, 2) == 0, "chunk size: out-of-range index -> 0");

    /* Single-chunk boundaries (1..1024). */
    ASSERT(cuvs_batch_chunk_count(1, 1024) == 1 && cuvs_batch_chunk_size(1, 1, 0) == 1,
           "chunk: nq=1 -> [1]");
    ASSERT(cuvs_batch_chunk_count(1024, 1024) == 1 && cuvs_batch_chunk_size(1024, 1, 0) == 1024,
           "chunk: nq=1024 -> [1024]");

    /* 1025 splits evenly (513 + 512), never leaving a 1-query tail chunk. */
    ASSERT(cuvs_batch_chunk_count(1025, 1024) == 2 &&
           cuvs_batch_chunk_size(1025, 2, 0) == 513 &&
           cuvs_batch_chunk_size(1025, 2, 1) == 512,
           "chunk: nq=1025 -> [513, 512]");

    /* 2000 splits into [1000, 1000]; 4096 splits into 4 x 1024. */
    ASSERT(cuvs_batch_chunk_count(2000, 1024) == 2 &&
           cuvs_batch_chunk_size(2000, 2, 0) == 1000 &&
           cuvs_batch_chunk_size(2000, 2, 1) == 1000,
           "chunk: nq=2000 -> [1000, 1000]");
    ASSERT(cuvs_batch_chunk_count(4096, 1024) == 4 &&
           cuvs_batch_chunk_size(4096, 4, 0) == 1024 &&
           cuvs_batch_chunk_size(4096, 4, 3) == 1024,
           "chunk: nq=4096 -> 4x1024");

    /* Exhaustive partition invariant across 1..4096: sum == nq, each chunk in [1..1024],
     * spread <= 1, and every multi-chunk batch has every chunk >= 512 (>= 2*SM on A100/H100). */
    int invariant_ok = 1;
    for (int nq = 1; nq <= 4096 && invariant_ok; nq++)
    {
        int nchunks = cuvs_batch_chunk_count(nq, 1024);
        int sum = 0;
        int first = cuvs_batch_chunk_size(nq, nchunks, 0);
        int last = cuvs_batch_chunk_size(nq, nchunks, nchunks - 1);
        if (nchunks < 1 || first > 1024 || last < 1 || first - last > 1)
            invariant_ok = 0;
        if (nq > 1024 && last < 512)
            invariant_ok = 0;
        for (int c = 0; c < nchunks; c++)
        {
            int sz = cuvs_batch_chunk_size(nq, nchunks, c);
            if (sz < last || sz > first)
                invariant_ok = 0;
            sum += sz;
        }
        if (sum != nq)
            invariant_ok = 0;
    }
    ASSERT(invariant_ok, "chunk: partition & balance invariant holds for all nq in 1..4096");
}

int
main(void)
{
    test_tid_roundtrip();
    test_build_cap_cgroup();
    test_parse_index_filename();
    test_proto_frame_layout();
    test_status_str();
    test_u64_sorted_set();
    test_circuit_breaker();
    test_circuit_breaker_status_classification();
    test_circuit_transient_ttl_half_open();
    test_circuit_half_open_failure_reopens();
    test_circuit_permanent_stays_open();
    test_circuit_ttl_zero();
    test_circuit_reason_classification();
    test_circuit_exec_action();
    test_crc32();
    test_crc32_fast_matches_reference();
    test_crc32_combine();
    test_crc32_parallel();
    test_crc_threads();
    test_vectors_read_multichunk();
    test_tids_roundtrip();
    test_tids_rejections();
    test_vectors_roundtrip();
    test_vectors_write_multi();
    test_vectors_rejections();
    test_cagra_search_params();
    test_rmm_pool_size();
    test_gpu_devices_parse();
    test_condense_search_error();
    test_bf_batch_group();
    test_shards_roundtrip();
    test_shards_rejections();
    test_auto_shard_count();
    test_delta_format();
    test_tombstone_format();
    test_tombstone_bounds();
    test_tombstone_absorbed();
    test_pair_file();
    test_xlog_scan();
    test_first_unique_tids();
    test_lat_histogram();
    test_metric_from_opclass();
    test_cagra_graph_degree_policy();
    test_batch_chunking();
    test_filter_refusal();
#ifdef CUVS_TEST_HOOKS
    test_fault_hook();
#endif

    printf("[INFO] cuvs_util unit tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0)
        printf("[OK] all tests passed\n");
    return g_fail == 0 ? 0 : 1;
}

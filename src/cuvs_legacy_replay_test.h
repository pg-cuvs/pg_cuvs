/* PostgreSQL-side validation for interrupted legacy REINDEX recovery. */
#include <openssl/sha.h>
#include <poll.h>

typedef struct CuvsReplayRecord {
    uint64_t tid;
    unsigned char *vector;
} CuvsReplayRecord;

static int
cuvs_replay_source_fd(const char *dir, size_t number, const int *sources)
{
    char path[MAXPGPATH];

    if (sources)
        return sources[number];
    snprintf(path, sizeof(path), "%s/%s", dir, cuvs_replay_sources[number]);
    return OpenTransientFile(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
}

static unsigned char *
cuvs_test_replay_read(const char *dir, size_t number, const CuvsReplayStamp *stamp,
                      const int *sources, size_t limit)
{
    unsigned char *body;
    int fd;

    if (!stamp->ino || !stamp->size || stamp->size > limit || stamp->size > MaxAllocSize)
        return NULL;
    body = palloc_extended(stamp->size, MCXT_ALLOC_NO_OOM);
    if (!body)
        return NULL;
    fd = cuvs_replay_source_fd(dir, number, sources);
    if (fd < 0 || pread(fd, body, stamp->size, 0) != (ssize_t)stamp->size)
    {
        pfree(body);
        body = NULL;
    }
    if (!sources && fd >= 0)
        CloseTransientFile(fd);
    return body;
}

static bool
cuvs_replay_read_tids(const char *dir, CuvsReplaySelection *selection, const int *sources,
                      CuvsTidsHeader *tids)
{
    const CuvsReplayStamp *stamp = &selection->sources[1];
    uint32_t crc;
    int fd = cuvs_replay_source_fd(dir, 1, sources);
    if (fd < 0)
        return false;
    bool ok = pread(fd, tids, sizeof(*tids), 0) == sizeof(*tids) &&
        tids->magic == CUVS_TIDS_MAGIC && tids->version == CUVS_TIDS_VERSION &&
        tids->n_vecs > 0 && tids->n_vecs <= CUVS_TIDS_MAX_VECS &&
        tids->dim > 0 && tids->dim <= CUVS_VECTORS_MAX_DIM &&
        stamp->size == sizeof(*tids) + (uint64_t)tids->n_vecs * sizeof(uint64_t) &&
        cuvs_replay_digest_fd(fd, stamp, selection->canonical_hash[1], &crc) &&
        crc == tids->body_crc32;
    if (!sources)
        CloseTransientFile(fd);
    return ok;
}

static int
cuvs_test_replay_cmp(const void *a, const void *b)
{
    uint64_t left = ((const CuvsReplayRecord *)a)->tid;
    uint64_t right = ((const CuvsReplayRecord *)b)->tid;
    return (left > right) - (left < right);
}

static bool
cuvs_test_replay_heap(Relation index, const CuvsReplaySelection *selection, CuvsReplayRecord *physical,
                      size_t total, uint32 dim, size_t *selected)
{
    Relation heap;
    TupleTableSlot *slot;
    AttrNumber attr;
    volatile bool ok = true;

    if (!index->rd_index || index->rd_index->indnatts != 1 ||
        (attr = index->rd_index->indkey.values[0]) < 0)
        return false;
    heap = table_open(index->rd_index->indrelid, AccessShareLock);
    slot = table_slot_create(heap, NULL);
    if (heap->rd_rel->relfilenode != selection->heap_rfn)
        ok = false;
    *selected = 0;
    if (ok && total > 0)
    {
        MemoryContext volatile caller_ctx = CurrentMemoryContext;
        IndexInfo *volatile info = NULL;
        EState *volatile estate = NULL;
        Oid volatile saved_user = InvalidOid;
        int volatile saved_sec = 0;
        int volatile nest_level = 0;
        bool volatile restricted = false;

        PG_TRY();
        {
            if (attr == 0)
            {
                Oid uid;
                int sec;
                GetUserIdAndSecContext(&uid, &sec);
                saved_user = uid;
                saved_sec = sec;
                SetUserIdAndSecContext(heap->rd_rel->relowner,
                                       sec | SECURITY_RESTRICTED_OPERATION);
                nest_level = NewGUCNestLevel();
                restricted = true;
                estate = CreateExecutorState();
                if (ActiveSnapshotSet())
                    estate->es_snapshot = GetActiveSnapshot();
                info = BuildIndexInfo(index);
            }
            qsort(physical, total, sizeof(*physical), cuvs_test_replay_cmp);
            for (size_t i = 0; ok && i < total;)
            {
                size_t end = i + 1;
                uint32_t block;
                uint16_t offset;
                ItemPointerData tid;
                while (end < total && physical[end].tid == physical[i].tid)
                    end++;
                cuvs_tid_decode(physical[i].tid, &block, &offset);
                ItemPointerSet(&tid, block, offset);
                ExecClearTuple(slot);
                /* Keep physical versions still visible to older snapshots. A pruned
                 * version cannot be returned by any snapshot, and known aborted
                 * versions are never visible. The heap still filters MVCC at search. */
                if (table_tuple_fetch_row_version(heap, &tid, SnapshotAny, slot))
                {
                    bool isnull;
                    Datum xmin = slot_getsysattr(slot, MinTransactionIdAttributeNumber, &isnull);
                    if (isnull)
                        ok = false;
                    else if (!TransactionIdDidAbort(DatumGetTransactionId(xmin)))
                    {
                        size_t match = i;
                        if (attr > 0)
                        {
                            Datum value = slot_getattr(slot, attr, &isnull);
                            PgVector *v = isnull ? NULL : DatumGetPgVector(value);
                            if (v && v->dim == dim)
                                while (match < end && memcmp(v->x, physical[match].vector, dim * sizeof(float)) != 0)
                                    match++;
                            else
                                match = end;
                        }
                        else
                        {
                            Datum values[INDEX_MAX_KEYS];
                            bool nulls[INDEX_MAX_KEYS];
                            ExprContext *econtext = GetPerTupleExprContext(estate);
                            MemoryContext oldctx;
                            PgVector *v;

                            ResetExprContext(econtext);
                            econtext->ecxt_scantuple = slot;
                            oldctx = MemoryContextSwitchTo(econtext->ecxt_per_tuple_memory);
                            FormIndexDatum(info, slot, estate, values, nulls);
                            v = nulls[0] ? NULL : DatumGetPgVector(values[0]);
                            if (v && v->dim == dim)
                                while (match < end && memcmp(v->x, physical[match].vector, dim * sizeof(float)) != 0)
                                    match++;
                            else
                                match = end;
                            MemoryContextSwitchTo(oldctx);
                        }
                        if (match < end)
                            physical[(*selected)++] = physical[match];
                        else
                            ok = false;  /* reused or mismatched live TID */
                    }
                }
                i = end;
            }
        }
        PG_FINALLY();
        {
            MemoryContextSwitchTo(caller_ctx);
            if (estate)
                FreeExecutorState(estate);
            if (restricted)
            {
                AtEOXact_GUC(false, nest_level);
                SetUserIdAndSecContext(saved_user, saved_sec);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_close(heap, AccessShareLock);
        }
        PG_END_TRY();
        return ok;
    }
    ExecDropSingleTupleTableSlot(slot);
    table_close(heap, AccessShareLock);
    return ok;
}

/* Capture the PG-owned pending journal with the heap ShareLock held.
 * Subsequent writers retry until that generation has been published. */
static bool
cuvs_replay_pending_delta(const CuvsReplaySelection *selection,
                          unsigned char **bytes, size_t *len)
{
    char dir[MAXPGPATH], path[MAXPGPATH];
    struct stat st;
    int fd;
    *bytes = NULL;
    *len = 0;
    cuvs_legacy_pg_archive(dir, sizeof(dir), (Oid)selection->index, selection->xid);
    if (lstat(dir, &st) != 0)
        return errno == ENOENT;   /* Intent produced by a prior version. */
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return false;
    snprintf(path, sizeof(path), "%s/sealed", dir);
    fd = OpenTransientFile(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    CloseTransientFile(fd);
    if (!cuvs_legacy_pg_sync_dir(dir))
        return false;
    snprintf(path, sizeof(path), "%s/pending.delta", dir);
    fd = OpenTransientFile(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT;
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_size >= sizeof(CuvsDeltaHeader) && (uint64_t)st.st_size <= MaxAllocSize;
    if (ok)
    {
        *len = st.st_size;
        *bytes = palloc_extended(*len, MCXT_ALLOC_NO_OOM);
        ok = *bytes && pread(fd, *bytes, *len, 0) == (ssize_t)*len;
    }
    CloseTransientFile(fd);
    return ok;
}

static bool
cuvs_test_replay_install_file(const char *dir, const char *name, const void *body, size_t size)
{
    char stage[MAXPGPATH], final[MAXPGPATH];
    int fd;
    bool ok;

    snprintf(stage, sizeof(stage), "%s/%s.tmp", dir, name);
    snprintf(final, sizeof(final), "%s/%s", dir, name);
    unlink(stage);
    fd = OpenTransientFile(stage, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW);
    if (fd < 0)
        return false;
    ok = write(fd, body, size) == (ssize_t)size && pg_fsync(fd) == 0;
    if (CloseTransientFile(fd) != 0 || !ok || rename(stage, final) != 0)
    {
        unlink(stage);
        return false;
    }
    return true;
}

static bool
cuvs_test_prepare_legacy_selection(Relation index, const char *dir, CuvsReplaySelection *selection, const int *sources)
{
    CuvsTidsHeader tids;
    CuvsPair pair;
    CuvsXlogHeader xh;
    CuvsDeltaHeader delta;
    size_t xn = 0, dn = 0, pn = 0, pending_len, total, selected, stride, dstride, length;
    unsigned char *body, *pa, *xlog, *dlog, *pending, *saved, *intent;
    CuvsReplayRecord *physical;
    unsigned live_heap, table_oid, prior, proposed, heap, old;
    unsigned long long xid, sysid;
    char trailing;
    CuvsReplayStamp now;

    for (size_t i = 0; i < CUVS_TEST_REPLAY_SOURCES; i++)
        if ((sources ? cuvs_test_replay_fd_stamp(sources[i], &selection->sources[i]) :
             cuvs_test_replay_stamp(dir, cuvs_replay_sources[i], &selection->sources[i])) != 0)
            return false;
    if (!cuvs_replay_read_tids(dir, selection, sources, &tids))
        return false;
    stride = cuvs_xlog_record_bytes(tids.dim);
    dstride = cuvs_delta_record_bytes(tids.dim);

    pa = cuvs_test_replay_read(dir, 2, &selection->sources[2], sources, sizeof(CuvsPair));
    xlog = cuvs_test_replay_read(dir, 4, &selection->sources[4], sources,
                                 MaxAllocSize);
    dlog = cuvs_test_replay_read(dir, 5, &selection->sources[5], sources,
                                 MaxAllocSize);
    saved = cuvs_test_replay_read(dir, 3, &selection->sources[3], sources, 128);
    intent = cuvs_test_replay_read(dir, 7, &selection->sources[7], sources, 128);
    if (!pa || !saved || !intent || (selection->sources[4].ino && !xlog) ||
        (selection->sources[5].ino && !dlog))
        return false;
    char *saved_text = pnstrdup((char *)saved, selection->sources[3].size);
    char *intent_text = pnstrdup((char *)intent, selection->sources[7].size);
    if (sscanf(saved_text, "%u %u %u", &live_heap, &table_oid, &prior) != 3 ||
        live_heap != selection->heap_rfn || table_oid != index->rd_index->indrelid ||
        prior != selection->old_rfn ||
        sscanf(intent_text, "%u %u %u %llu %llu %c", &proposed, &heap, &old, &xid, &sysid, &trailing) != 5 ||
        proposed != selection->new_rfn || heap != selection->heap_rfn || old != selection->old_rfn ||
        xid != selection->xid || sysid != selection->sysid)
        return false;
    cuvs_pair_init(&pair, tids.n_vecs, tids.body_crc32, selection->sources[0].size,
                   selection->sources[0].msec, selection->sources[0].mnsec, selection->sources[0].ino);
    if (!cuvs_pair_matches(pa, selection->sources[2].size, &pair))
        return false;
    if (xlog)
    {
        CuvsXlogScan scan;
        if (selection->sources[4].size < sizeof(xh))
            return false;
        memcpy(&xh, xlog, sizeof(xh));
        cuvs_xlog_scan(xlog, selection->sources[4].size, tids.dim, tids.metric,
                       tids.n_vecs, tids.body_crc32, &scan);
        if (scan.cls != CUVS_XLOG_REPLAY || scan.n_rows < 0 ||
            scan.base_graph_inode != selection->sources[0].ino ||
            scan.n_rows != xh.synced_rows ||
            selection->sources[4].size != sizeof(xh) + scan.n_rows * stride)
            return false;
        xn = scan.n_rows;
    }
    if (dlog)
    {
        if (selection->sources[5].size < sizeof(delta))
            return false;
        memcpy(&delta, dlog, sizeof(delta));
        if (cuvs_delta_validate(&delta, selection->sources[5].size - sizeof(delta)) != 0 ||
            delta.dim != tids.dim || delta.metric != tids.metric ||
            delta.base_tids_crc32 != tids.body_crc32)
            return false;
        dn = delta.n_rows;
    }
    if (!cuvs_replay_pending_delta(selection, &pending, &pending_len))
        return false;
    if (pending)
    {
        CuvsDeltaHeader header;
        memcpy(&header, pending, sizeof(header));
        if (header.dim != tids.dim || header.metric != tids.metric || header.base_tids_crc32 != 0 ||
            cuvs_delta_validate(&header, pending_len - sizeof(header)) != 0)
            return false;
        pn = header.n_rows;
    }
    total = xn + dn + pn;
    if (total > MaxAllocSize / sizeof(*physical) || total > (MaxAllocSize - sizeof(xh)) / stride)
        return false;
    physical = palloc_extended(Max(total, 1) * sizeof(*physical), MCXT_ALLOC_NO_OOM);
    if (!physical)
        return false;
    for (size_t i = 0; i < xn; i++)
    {
        unsigned char *record = xlog + sizeof(xh) + i * stride;
        memcpy(&physical[i].tid, record + sizeof(uint64_t), sizeof(uint64_t));
        physical[i].vector = record + 24;
    }
    for (size_t i = 0; i < dn; i++)
    {
        unsigned char *record = dlog + sizeof(delta) + i * dstride;
        memcpy(&physical[xn + i].tid, record, sizeof(uint64_t));
        physical[xn + i].vector = record + sizeof(uint64_t);
    }
    for (size_t i = 0; i < pn; i++)
    {
        unsigned char *record = pending + sizeof(delta) + i * dstride;
        memcpy(&physical[xn + dn + i].tid, record, sizeof(uint64_t));
        physical[xn + dn + i].vector = record + sizeof(uint64_t);
    }
    if (!cuvs_test_replay_heap(index, selection, physical, total, tids.dim, &selected))
        return false;

    length = sizeof(xh) + selected * stride;
    if (length > MaxAllocSize)
        return false;
    body = palloc_extended(length, MCXT_ALLOC_NO_OOM);
    if (!body)
        return false;
    cuvs_xlog_header_init(&xh, tids.dim, tids.metric, tids.n_vecs, tids.body_crc32, selection->sources[0].ino);
    xh.synced_rows = selected;
    xh.synced_rows_crc = cuvs_crc32(&xh.synced_rows, sizeof(xh.synced_rows));
    memcpy(body, &xh, sizeof(xh));
    for (size_t i = 0; i < selected; i++)
        cuvs_xlog_record_encode(body + sizeof(xh) + i * stride, tids.dim,
                               tids.n_vecs + i, physical[i].tid, i, (float *)physical[i].vector);

    int graph_fd = cuvs_replay_source_fd(dir, 0, sources);
    bool graph_ok = cuvs_replay_digest_fd(graph_fd, &selection->sources[0],
                                         selection->canonical_hash[0], NULL);
    if (!sources && graph_fd >= 0)
        CloseTransientFile(graph_fd);
    if (!graph_ok ||
        !SHA256(pa, selection->sources[2].size, selection->canonical_hash[2]) ||
        !SHA256(saved, selection->sources[3].size, selection->canonical_hash[3]) ||
        !SHA256(body, length, selection->canonical_hash[4]))
        return false;
    for (size_t i = 0; i < CUVS_TEST_REPLAY_SOURCES; i++)
        if ((sources ? cuvs_test_replay_fd_stamp(sources[i], &now) :
             cuvs_test_replay_stamp(dir, cuvs_replay_sources[i], &now)) != 0 ||
            memcmp(&now, &selection->sources[i], sizeof(now)) != 0)
            return false;
    if (!cuvs_test_replay_install_file(dir, "selected.xlog", body, length) ||
        cuvs_test_replay_stamp(dir, "selected.xlog", &selection->journal) != 0 ||
        !cuvs_test_replay_install_file(dir, "selection", selection, sizeof(*selection)))
        return false;
    int fd = OpenTransientFile(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0)
        return false;
    bool ok = pg_fsync(fd) == 0;
    CloseTransientFile(fd);
    return ok;
}

/* SHA checking is outside the daemon registry lock, while the backend
 * holds the selector and the same heap lock used during preparation. */
static bool
cuvs_test_replay_verify_completed(const char *dir, const CuvsReplaySelection *selection,
                                  const int *sources)
{
    CuvsReplayComplete complete;
    char path[MAXPGPATH];
    struct stat st;
    int fd;
    bool ok;

    snprintf(path, sizeof(path), "%s/completed", dir);
    fd = sources ? sources[7] : OpenTransientFile(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == sizeof(complete) &&
        pread(fd, &complete, sizeof(complete), 0) == sizeof(complete);
    if (!sources)
        CloseTransientFile(fd);
    if (!ok || complete.magic != CUVS_TEST_REPLAY_COMPLETE_MAGIC ||
        complete.sysid != selection->sysid || complete.xid != selection->xid ||
        complete.db != selection->db || complete.index != selection->index ||
        complete.old_rfn != selection->old_rfn || complete.new_rfn != selection->new_rfn ||
        complete.heap_rfn != selection->heap_rfn)
        return false;
    for (size_t i = 0; i < CUVS_TEST_REPLAY_CANONICAL; i++)
    {
        unsigned char hash[32];
        char name[96];
        CuvsReplayStamp before, after;
        snprintf(name, sizeof(name), "%u_%u.%s", (uint32_t)complete.db,
                 (uint32_t)complete.index, cuvs_replay_canonical[i]);
        if (cuvs_test_replay_stamp(cuvs_index_dir, name, &before) != 0 ||
            !cuvs_test_replay_published_matches(&before, &complete.canonical[i]))
            return false;
        snprintf(path, sizeof(path), "%s/%s", cuvs_index_dir, name);
        fd = sources && sources[i] >= 0 ? sources[i] :
            OpenTransientFile(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0)
            return false;
        ok = cuvs_replay_digest_fd(fd, &before, hash, NULL) &&
            memcmp(hash, complete.hash[i], sizeof(hash)) == 0;
        if (!sources || sources[i] < 0)
            CloseTransientFile(fd);
        if (!ok || cuvs_test_replay_stamp(cuvs_index_dir, name, &after) != 0 ||
            memcmp(&before, &after, sizeof(before)) != 0)
            return false;
    }
    return true;
}

/* Serializes preparation per index, independently of the daemon registry.
 * The lock stays held until the daemon has validated the staged manifest. */
static bool
cuvs_test_replay_dirty(Relation index, const char *dir, unsigned old_rfn, unsigned new_rfn,
                       uint32 heap_rfn, uint64_t xid, bool check_index_rfn)
{
    char path[MAXPGPATH];
    volatile int lock = -1;
    volatile int result = CUVS_STATUS_ERROR;
    MemoryContext volatile work = NULL;
    MemoryContext volatile previous = NULL;
    Oid heap = index->rd_index->indrelid;
    CuvsReplaySelection selection = {.sysid = GetSystemIdentifier(), .xid = xid,
        .db = MyDatabaseId, .index = RelationGetRelid(index), .old_rfn = old_rfn,
        .new_rfn = new_rfn, .heap_rfn = heap_rfn};

    /* Keep the verified heap tuples stable through the publication RPC.
     * Never wait behind a writer while holding the caller's index lock. */
    if (!ConditionalLockRelationOid(heap, ShareLock))
        return true;
    PG_TRY();
    {
        snprintf(path, sizeof(path), "%s/select.lock", dir);
        lock = OpenTransientFile(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK);
        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0)
        {
#ifdef CUVS_TEST_HOOKS
            const char *gate = getenv("CUVS_TEST_LEGACY_AUTO_SELECT_GATE");
            if (gate)
            {
                int fd = OpenTransientFile(gate, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
                if (fd >= 0)
                {
                    struct pollfd pfd = {.fd = fd, .events = POLLIN};
                    elog(LOG, "[legacy_auto_replay] selected owner index=%u", RelationGetRelid(index));
                    (void)poll(&pfd, 1, 5000);
                    CloseTransientFile(fd);
                }
            }
#endif
            work = AllocSetContextCreate(CurrentMemoryContext, "legacy replay fixture", ALLOCSET_DEFAULT_SIZES);
            previous = MemoryContextSwitchTo(work);
            struct stat done;
            snprintf(path, sizeof(path), "%s/completed", dir);
            int seen = lstat(path, &done);
            uint32 phase = seen == 0 ? CUVS_LEGACY_REINDEX_CLEANUP : CUVS_LEGACY_REINDEX_ABORT;
            bool prepared = seen == 0 ? cuvs_test_replay_verify_completed(dir, &selection, NULL) :
                errno == ENOENT && cuvs_test_prepare_legacy_selection(index, dir, &selection, NULL);
            MemoryContextSwitchTo(previous);
            MemoryContextDelete(work);
            work = NULL;
            if (prepared && (!check_index_rfn || index->rd_rel->relfilenode == old_rfn) &&
                cuvs_heap_rfn_of(index) == heap_rfn)
                result = cuvs_ipc_legacy_reindex(cuvs_socket_path, phase,
                    MyDatabaseId, RelationGetRelid(index), new_rfn, heap_rfn, xid,
                    GetSystemIdentifier(), NULL, 0);
        }
        if (result == CUVS_STATUS_OK)
            cuvs_legacy_pg_clear(RelationGetRelid(index), xid);
    }
    PG_FINALLY();
    {
        if (work)
        {
            MemoryContextSwitchTo(previous);
            MemoryContextDelete(work);
        }
        if (lock >= 0)
            CloseTransientFile(lock);
        UnlockRelationOid(heap, ShareLock);
    }
    PG_END_TRY();
    return result != CUVS_STATUS_OK;
}

/* Open the PG-owned build record for a split-UID restore. Recreate it with the
 * existing 0644 build-record mode if an interrupted abort left ENOENT, or
 * replace a daemon-owned record in a non-sticky shared directory where PG can
 * unlink it to heal prior ownership drift without widening permissions. */
static int
cuvs_split_open_identity(const char *path)
{
    struct stat st;
    bool created = false;
    int fd = OpenTransientFile(path, O_RDWR | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && errno == EACCES &&
        lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid != geteuid() &&
        unlink(path) == 0)
        errno = ENOENT;
    if (fd < 0 && errno == ENOENT)
    {
        fd = OpenTransientFile(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0)
            return -1;
        created = true;
        if (fchmod(fd, 0644) != 0 || !cuvs_legacy_pg_sync_dir(cuvs_index_dir))
        {
            CloseTransientFile(fd);
            unlink(path);
            return -1;
        }
    }
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid())
    {
        CloseTransientFile(fd);
        if (created)
            unlink(path);
        return -1;
    }
    return fd;
}

/* Remove PG-owned live .delta / .deltaproof before stamping the preserved
 * archive copy so link-count ctime changes happen before manifest creation and
 * a different-UID daemon in a sticky directory never hits EPERM on unlink. */
static bool
cuvs_split_unlink_pg_deltas(Oid index_oid)
{
    static const char *const delta_parts[] = {"delta", "deltaproof"};
    char path[MAXPGPATH];
    struct stat st;
    for (size_t i = 0; i < lengthof(delta_parts); i++)
    {
        snprintf(path, sizeof(path), "%s/%u_%u.%s", cuvs_index_dir,
                 MyDatabaseId, index_oid, delta_parts[i]);
        if (lstat(path, &st) != 0)
        {
            if (errno == ENOENT)
                continue;
            return false;
        }
        if (S_ISREG(st.st_mode) && st.st_uid == geteuid())
        {
            if (unlink(path) != 0 && errno != ENOENT)
                return false;
        }
    }
    return true;
}

/* The backend keeps its files private. The daemon lends read-only source
 * descriptors and holds its per-index selector for the whole exchange. */
static bool
cuvs_test_replay_split(Relation index, unsigned old_rfn, unsigned new_rfn, uint32 heap_rfn, uint64_t xid,
                       bool check_index_rfn)
{
    char temp[] = "/tmp/pgcuvs-replay-XXXXXX", path[MAXPGPATH];
    int sources[CUVS_TEST_REPLAY_SOURCES];
    volatile int sock = -1, manifest = -1, journal = -1, identity = -1, pg_lock = -1;
    volatile int result = CUVS_STATUS_ERROR;
    MemoryContext volatile work = NULL;
    MemoryContext volatile previous = NULL;
    uint32_t mode;
    Oid heap = index->rd_index->indrelid;
    CuvsReplaySelection selection = {.sysid = GetSystemIdentifier(), .xid = xid, .db = MyDatabaseId,
        .index = RelationGetRelid(index), .old_rfn = old_rfn, .new_rfn = new_rfn, .heap_rfn = heap_rfn};

    if (!ConditionalLockRelationOid(heap, ShareLock))
        return true;
    for (size_t i = 0; i < CUVS_TEST_REPLAY_SOURCES; i++)
        sources[i] = -1;
    if (!mkdtemp(temp))
    {
        UnlockRelationOid(heap, ShareLock);
        return true;
    }
    PG_TRY();
    {
        sock = cuvs_ipc_legacy_export(cuvs_socket_path, MyDatabaseId, RelationGetRelid(index),
                                     new_rfn, heap_rfn, xid, selection.sysid, sources,
                                     CUVS_TEST_REPLAY_SOURCES, &mode);
        if (sock >= 0 && mode == CUVS_LEGACY_EXCHANGE_CLEANUP && sources[7] >= 0 &&
            cuvs_test_replay_verify_completed(temp, &selection, sources))
            result = cuvs_ipc_legacy_import(sock, -1, -1, -1, -1, -1);
        if (sock >= 0 && mode == CUVS_LEGACY_EXCHANGE_RESTORE &&
            (!check_index_rfn || index->rd_rel->relfilenode == old_rfn) && cuvs_heap_rfn_of(index) == heap_rfn)
        {
            bool pg_ok = true;
            if (index->rd_rel->relam != get_am_oid("cagra", true))
            {
                int lfd = -1;
                int rrc = cuvs_legacy_pg_restore_locked(RelationGetRelid(index), xid,
                                                        old_rfn, new_rfn, heap_rfn, &lfd);
                pg_lock = lfd;
                if (rrc == 0)
                    result = CUVS_STATUS_OK;
                else
                    pg_ok = (rrc > 0);
            }
            if (pg_ok && result != CUVS_STATUS_OK)
            {
                snprintf(path, sizeof(path), "%s/%u_%u.relfilenode", cuvs_index_dir,
                         MyDatabaseId, RelationGetRelid(index));
                identity = cuvs_split_open_identity(path);
                if (identity >= 0)
                    result = cuvs_ipc_legacy_import(sock, -1, -1, identity, -1, -1);
            }
        }
        if (sock >= 0 && mode == CUVS_LEGACY_EXCHANGE_SELECT)
        {
            char archive[MAXPGPATH];
            cuvs_legacy_pg_archive(archive, sizeof(archive), RelationGetRelid(index), xid);
            for (size_t i = 0; i < 2; i++)
            {
                size_t slot = i ? 8 : 5;
                snprintf(path, sizeof(path), "%s/%s", archive, legacy_pg_parts[i]);
                if (sources[slot] < 0)
                    sources[slot] = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            }
        }
        bool prepared = false;
        if (sock >= 0 && mode == CUVS_LEGACY_EXCHANGE_SELECT &&
            cuvs_split_unlink_pg_deltas(RelationGetRelid(index)))
        {
            work = AllocSetContextCreate(CurrentMemoryContext, "legacy replay selection", ALLOCSET_DEFAULT_SIZES);
            previous = MemoryContextSwitchTo(work);
            prepared = cuvs_test_prepare_legacy_selection(index, temp, &selection, sources);
            MemoryContextSwitchTo(previous);
            MemoryContextDelete(work);
            work = NULL;
        }
        if (prepared && (!check_index_rfn || index->rd_rel->relfilenode == old_rfn) && cuvs_heap_rfn_of(index) == heap_rfn)
        {
            snprintf(path, sizeof(path), "%s/selection", temp);
            manifest = OpenTransientFile(path, O_RDONLY | O_NOFOLLOW);
            snprintf(path, sizeof(path), "%s/selected.xlog", temp);
            journal = OpenTransientFile(path, O_RDONLY | O_NOFOLLOW);
            snprintf(path, sizeof(path), "%s/%u_%u.relfilenode", cuvs_index_dir, MyDatabaseId, RelationGetRelid(index));
            identity = cuvs_split_open_identity(path);
            if (manifest >= 0 && journal >= 0 && identity >= 0)
                result = cuvs_ipc_legacy_import(sock, manifest, journal, identity, sources[5], sources[8]);
        }
        if (result == CUVS_STATUS_OK)
            cuvs_legacy_pg_clear(RelationGetRelid(index), xid);
    }
    PG_FINALLY();
    {
        if (work)
        {
            MemoryContextSwitchTo(previous);
            MemoryContextDelete(work);
        }
        if (pg_lock >= 0)
            close(pg_lock);
        if (sock >= 0)
            close(sock);
        for (size_t i = 0; i < CUVS_TEST_REPLAY_SOURCES; i++)
            if (sources[i] >= 0)
                close(sources[i]);
        if (manifest >= 0) CloseTransientFile(manifest);
        if (journal >= 0) CloseTransientFile(journal);
        if (identity >= 0) CloseTransientFile(identity);
        static const char *const names[] = {"selection", "selection.tmp", "selected.xlog", "selected.xlog.tmp"};
        for (size_t i = 0; i < sizeof(names)/sizeof(names[0]); i++)
        {
            snprintf(path, sizeof(path), "%s/%s", temp, names[i]);
            unlink(path);
        }
        rmdir(temp);
        UnlockRelationOid(heap, ShareLock);
    }
    PG_END_TRY();
    return result != CUVS_STATUS_OK;
}

"""Source-structure invariant: every write into a build corpus mapping goes through cuvs_corpus_write.

A T2 (named /dev/shm) corpus is sparse until cuvs_corpus_ensure allocates it; a memcpy into a page /dev/shm cannot
supply ends the writing process with SIGBUS. cuvs_corpus_write ensures, then copies. This check fails when a memcpy,
memmove or memset in src/*.c writes into a corpus base pointer or an alias of it (bs->vectors, bs.vectors) anywhere
else, and when cuvs_corpus_write stops ensuring first. CPU source conformance only. Every check is paired with a source
mutant that must be detected.
"""
from pathlib import Path
import argparse
import json
import re

ROOT = Path(__file__).resolve().parents[2]
DEST = re.compile(r'\b(memcpy|memmove|memset)\s*\(\s*(\([^)]*\)\s*)?\(?\s*([^,]*)')
CORPUS_DEST = re.compile(r'(corpus\s*(\.|->)\s*base|\bc\s*->\s*base|\bbs\s*(\.|->)\s*vectors)')
# A pointer derived from a corpus base (`float *dst = bs->vectors + n * dim;` then a write through dst, as main did) and an
# element written through the base (`bs->vectors[i] = x`) bypass cuvs_corpus_write as a memcpy into it does.
DERIVE = re.compile(r'=\s*[^;=]*?\b(bs\s*(?:\.|->)\s*vectors|corpus\s*(?:\.|->)\s*base|\bc\s*->\s*base)\s*\+')
INDEX = re.compile(r'\b(bs\s*(?:\.|->)\s*vectors|corpus\s*(?:\.|->)\s*base)\s*\[[^\]]*\]\s*=(?!=)')


def check(files):
    bad = []
    for name, text in files.items():
        for m in DEST.finditer(text):
            dest = m.group(3)
            if not CORPUS_DEST.search(dest):
                continue
            line = text.count('\n', 0, m.start()) + 1
            fn_start = text.rfind('\ncuvs_corpus_write(', 0, m.start())
            in_writer = name == 'src/cuvs_build_corpus.c' and fn_start >= 0 and '\n}\n' not in text[fn_start:m.start()]
            heap = 'heap_vectors' in dest
            if not in_writer and not heap:
                bad.append(f'{name}:{line}: {m.group(0)[:80]}')
        for R in (DERIVE, INDEX):
            for m in R.finditer(text):
                line = text.count('\n', 0, m.start()) + 1
                fn_start = text.rfind('\ncuvs_corpus_write(', 0, m.start())
                in_writer = name == 'src/cuvs_build_corpus.c' and fn_start >= 0 and '\n}\n' not in text[fn_start:m.start()]
                if not in_writer:
                    bad.append(f'{name}:{line}: {text[m.start():m.start() + 80]}')
    assert not bad, ('DIRECT_CORPUS_WRITE', bad)
    # The IPC and daemon segments are sized by cuvs_shm_reserve, which allocates the pages; an ftruncate there would leave
    # them sparse (a write into a page /dev/shm cannot supply ends the writer with SIGBUS).
    # Backend-created IPC segments live in src/cuvs_ipc.c. src/pg_cuvs_server.c also truncates regular xlog and
    # direct-build files; those are not sparse /dev/shm segments, so the invariant stays scoped to the IPC writer.
    sized = ([f'src/cuvs_ipc.c:{files["src/cuvs_ipc.c"].count(chr(10), 0, m.start()) + 1}'
              for m in re.finditer(r'\bftruncate\s*\(', files['src/cuvs_ipc.c'])]
             if 'src/cuvs_ipc.c' in files else [])
    assert not sized, ('IPC_SEGMENT_FTRUNCATE', sized)
    w = files['src/cuvs_build_corpus.c']
    body = w[w.index('\ncuvs_corpus_write('):]
    body = body[:body.index('\n}\n')]
    assert body.index('cuvs_corpus_ensure(') < body.index('memcpy('), 'WRITE_ENSURES_FIRST'
    return 'PASS_SOURCE_CONFORMANCE_NOT_CUDA'


MUTANTS = [
    ('transient_bf_direct_copy', 'src/cuvs_ipc.c',
     'if (cuvs_corpus_write(&corpus, 0, corpus_vecs, vec_bytes, m, sizeof(m)) != 0',
     'if ((memcpy(corpus.base, corpus_vecs, vec_bytes), 0) != 0'),
    ('build_callback_direct_copy', 'src/pg_cuvs.c',
     '    cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),',
     '    memcpy(bs->vectors + bs->n_vecs * bs->dim, vec->x, (size_t) bs->dim * sizeof(float));\n    (void) cuvs_corpus_write_or_error;\n    if (0) cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),'),
    # the form of the defect on main: a pointer into the corpus, then memcpy through it
    ('main_alias_copy', 'src/pg_cuvs.c',
     '    cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),',
     '    float *dst = bs->vectors + (bs->n_vecs * bs->dim);\n    memcpy(dst, vec->x, (size_t) bs->dim * sizeof(float));\n    if (0) cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),'),
    ('element_write', 'src/pg_cuvs.c',
     '    cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),',
     '    for (int j = 0; j < bs->dim; j++) bs->vectors[bs->n_vecs * bs->dim + j] = vec->x[j];\n    if (0) cuvs_corpus_write_or_error(&bs->corpus, bs->vectors, (size_t) bs->n_vecs * bs->dim * sizeof(float),'),
    ('query_segment_ftruncate', 'src/cuvs_ipc.c',
     'if ((errno = cuvs_shm_reserve(fd, 0, vec_bytes, g_ipc_shm_err, sizeof(g_ipc_shm_err))) != 0)',
     'if ((errno = (ftruncate(fd, (off_t) vec_bytes) == 0 ? 0 : errno)) != 0)'),
    ('write_without_ensure', 'src/cuvs_build_corpus.c',
     '    int rc = cuvs_corpus_ensure(c, off + len, msg, msglen);\n    if (rc != 0)\n        return rc;\n    memcpy((char *) c->base + off, src, len);',
     '    int rc = 0;\n    memcpy((char *) c->base + off, src, len);\n    rc = cuvs_corpus_ensure(c, off + len, msg, msglen);'),
]


def main(output):
    out = Path(output).resolve(); out.mkdir(exist_ok=False)
    files = {str(p.relative_to(ROOT)): p.read_text() for p in sorted((ROOT / 'src').glob('*.c'))}
    result = dict(status=check(files), mutants=[], count=0)
    for name, path, old, new in MUTANTS:
        assert files[path].count(old) == 1, ('MUTANT_ANCHOR', name, files[path].count(old))
        m = dict(files); m[path] = files[path].replace(old, new, 1)
        try:
            check(m)
        except (AssertionError, ValueError) as e:
            result['mutants'].append(dict(name=name, status='PASS_SOURCE_MUTANT_DETECTED', reason=str(e)[:200]))
        else:
            raise AssertionError('SOURCE_MUTANT_SURVIVED:' + name)
    result['count'] = len(result['mutants'])
    (out / 'RESULT.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result))


if __name__ == '__main__':
    a = argparse.ArgumentParser(); a.add_argument('output'); main(a.parse_args().output)

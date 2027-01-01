/*
 * solve67.c - exact "ordered 67-point" solver
 *
 * Given a digit string (for example 3587909523), insert + - * / and
 * parentheses WITHOUT reordering the digits, and make the target (default 67).
 * Every digit is used exactly once; adjacent digits may be concatenated into
 * a multi-digit number (default; disable with --no-concat).
 *
 * Two engines are included:
 *   1. CPU: interval DP over exact rational numbers.  State is
 *          value -> bitset of operator masks (which of + - * / were used).
 *      This is complete and is also used to reconstruct/prove a result.
 *   2. GPU: optional OpenCL brute-force over all Catalan(n-1)*4^(n-1)
 *      expression trees / operator assignments.  Each OpenCL work-item
 *      evaluates one expression modulo four 16-bit primes; hits are verified
 *      exactly on the CPU.  If the GPU scan finds nothing, the exact CPU DP
 *      still runs, so the modular filter can never cause a wrong answer.
 *
 * Build (MinGW-w64 / GCC, Windows):
 *   gcc -O3 -march=native solve67.c -o solve67.exe
 * Build (Linux):
 *   gcc -O3 -march=native solve67.c -o solve67 -ldl
 *
 * OpenCL is loaded dynamically at run time (OpenCL.dll on Windows), so no
 * OpenCL SDK/import library is required to compile this file.
 */

#define _GNU_SOURCE
#define __USE_MINGW_ANSI_STDIO 1
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <dlfcn.h>
#  include <unistd.h>
#endif

#define MAXN 12
#define GPU_MAXN 10
#define MAXTOK 19
/* OpenCL drivers sometimes expose placeholder/duplicate devices that report a
   single compute unit; launching kernels on those devices crashes inside the
   driver.  Ignore them and fall back to CPU when nothing better exists. */
#define GPU_MIN_COMPUTE_UNITS 2
/* Inputs up to this length stay on the CPU fast path; 9-10 digit optimize
   mode fuses the CPU cost DP with the GPU flat scan. */
#define CPU_OPT_DP_FIRST_MAXN 8
#define MAX_CPU_THREADS 64

/* Cooperative cancellation flags for fused CPU+GPU searches. */
static volatile int g_cpu_abort = 0;
static volatile int g_gpu_abort = 0;

static void set_abort_flag(volatile int *f, int v)
{
#ifdef _WIN32
    InterlockedExchange((volatile LONG *)f, v);
#else
    *f = v;
#endif
}

static int cpu_worker_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int nt = (int)si.dwNumberOfProcessors;
    if (nt < 1) nt = 1;
    if (nt > MAX_CPU_THREADS) nt = MAX_CPU_THREADS;
    return nt;
#else
    return 1;
#endif
}

/* ------------------------------------------------------------------------- */
/* timing                                                                     */
/* ------------------------------------------------------------------------- */
static double now_sec(void)
{
#ifdef _WIN32
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER c;
    if (!init) { QueryPerformanceFrequency(&freq); init = 1; }
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
#endif
}

/* ------------------------------------------------------------------------- */
/* exact fractions (int64 numerator / positive int64 denominator)             */
/* ------------------------------------------------------------------------- */
typedef struct { int64_t n, d; } Frac;

static int frac_make(__int128 n, __int128 d, Frac *out)
{
    if (d == 0) return 0;
    if (d < 0) { n = -n; d = -d; }
    if (n == 0) { out->n = 0; out->d = 1; return 1; }

    unsigned __int128 a = (n < 0) ? (unsigned __int128)(-n) : (unsigned __int128)n;
    unsigned __int128 b = (unsigned __int128)d;
    while (b) {
        unsigned __int128 t = a % b;
        a = b;
        b = t;
    }
    n /= (__int128)a;
    d /= (__int128)a;
    if (n > INT64_MAX || n < INT64_MIN || d > INT64_MAX) return 0;
    out->n = (int64_t)n;
    out->d = (int64_t)d;
    return 1;
}

static inline Frac frac_from_int(int64_t x)
{
    Frac f; f.n = x; f.d = 1; return f;
}

static inline int frac_eq(Frac a, Frac b)
{
    return a.n == b.n && a.d == b.d;
}

static inline int frac_add(Frac a, Frac b, Frac *o)
{
    return frac_make((__int128)a.n * b.d + (__int128)b.n * a.d,
                     (__int128)a.d * b.d, o);
}
static inline int frac_sub(Frac a, Frac b, Frac *o)
{
    return frac_make((__int128)a.n * b.d - (__int128)b.n * a.d,
                     (__int128)a.d * b.d, o);
}
static inline int frac_mul(Frac a, Frac b, Frac *o)
{
    return frac_make((__int128)a.n * b.n, (__int128)a.d * b.d, o);
}
static inline int frac_div(Frac a, Frac b, Frac *o)
{
    if (b.n == 0) return 0;
    return frac_make((__int128)a.n * b.d, (__int128)a.d * b.n, o);
}

/* ------------------------------------------------------------------------- */
/* hash map: rational value -> 16-bit set of used-operator masks             */
/* den == 0 marks an empty slot.                                              */
/* ------------------------------------------------------------------------- */
typedef struct {
    int64_t num;
    int64_t den;
    uint16_t masks;
} Slot;

typedef struct {
    Slot *slots;
    size_t cap;
    size_t used;
} Map;

static inline uint64_t mix64(uint64_t x)
{
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27; x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

static inline uint64_t hash_frac(int64_t n, int64_t d)
{
    return mix64((uint64_t)n + 0x9e3779b97f4a7c15ULL) ^
           mix64((uint64_t)d + 0x517cc1b727220a95ULL);
}

static void map_init(Map *m, size_t cap)
{
    if (cap < 8) cap = 8;
    m->cap = cap;
    m->used = 0;
    m->slots = (Slot *)calloc(cap, sizeof(Slot));
    if (!m->slots) { fprintf(stderr, "out of memory\n"); exit(2); }
}

static void map_free(Map *m)
{
    free(m->slots);
    m->slots = NULL;
    m->cap = m->used = 0;
}

static void map_insert_raw(Map *m, int64_t n, int64_t d, uint16_t masks)
{
    size_t mask = m->cap - 1;
    size_t pos = (size_t)hash_frac(n, d) & mask;
    for (;;) {
        Slot *s = &m->slots[pos];
        if (s->den == 0) {
            s->num = n; s->den = d; s->masks = masks;
            m->used++;
            return;
        }
        if (s->num == n && s->den == d) {
            s->masks |= masks;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

static void map_grow(Map *m)
{
    size_t oldcap = m->cap;
    Slot *old = m->slots;
    size_t newcap = oldcap ? oldcap * 2 : 8;
    m->slots = (Slot *)calloc(newcap, sizeof(Slot));
    if (!m->slots) { fprintf(stderr, "out of memory\n"); exit(2); }
    m->cap = newcap;
    m->used = 0;
    for (size_t i = 0; i < oldcap; i++) {
        if (old[i].den != 0)
            map_insert_raw(m, old[i].num, old[i].den, old[i].masks);
    }
    free(old);
}

static inline void map_add(Map *m, const Frac *v, uint16_t masks)
{
    if (masks == 0) return;
    if ((m->used + 1) * 10 >= m->cap * 7) map_grow(m);

    size_t mask = m->cap - 1;
    size_t pos = (size_t)hash_frac(v->n, v->d) & mask;
    for (;;) {
        Slot *s = &m->slots[pos];
        if (s->den == 0) {
            s->num = v->n; s->den = v->d; s->masks = masks;
            m->used++;
            return;
        }
        if (s->num == v->n && s->den == v->d) {
            s->masks |= masks;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

static inline Slot *map_find(const Map *m, const Frac *v)
{
    size_t mask = m->cap - 1;
    size_t pos = (size_t)hash_frac(v->n, v->d) & mask;
    for (;;) {
        Slot *s = &m->slots[pos];
        if (s->den == 0) return NULL;
        if (s->num == v->n && s->den == v->d) return s;
        pos = (pos + 1) & mask;
    }
}

/* ------------------------------------------------------------------------- */
/* operator-mask helpers                                                      */
/* Maps use bit (1<<m), m in [0,15], to say "operator set m is achievable".  */
/* ------------------------------------------------------------------------- */
static uint16_t WITH_OP[4][1 << 16]; /* [op index 0..3][mask bitset] */

static void init_with_op(void)
{
    static const int opbit[4] = { 1, 2, 4, 8 };
    for (int k = 0; k < 4; k++) {
        for (unsigned bits = 0; bits < (1u << 16); bits++) {
            unsigned r = 0, x = bits;
            while (x) {
                int b = __builtin_ctz(x);
                x &= x - 1;
                r |= 1u << (b | opbit[k]);
            }
            WITH_OP[k][bits] = (uint16_t)r;
        }
    }
}

/* set of { i | j : i in A, j in B } */
static inline uint16_t merge_mask_bits(uint16_t A, uint16_t B)
{
    uint16_t r = 0;
    unsigned a = A;
    while (a) {
        int i = __builtin_ctz(a);
        a &= a - 1;
        unsigned b = B;
        while (b) {
            int j = __builtin_ctz(b);
            b &= b - 1;
            r |= (uint16_t)(1u << (i | j));
        }
    }
    return r;
}

/* pick exact masks ml,mr so that ml|mr|opbit == want.
   Non-track mode: any masks are fine. */
static int pick_masks(uint16_t am, uint16_t bm, int opbit, int want,
                      int track, int *ml_out, int *mr_out)
{
    if (!track) { *ml_out = 0; *mr_out = 0; return 1; }
    unsigned a = am;
    while (a) {
        int i = __builtin_ctz(a);
        a &= a - 1;
        unsigned b = bm;
        while (b) {
            int j = __builtin_ctz(b);
            b &= b - 1;
            if ((i | j | opbit) == want) {
                *ml_out = i; *mr_out = j; return 1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CPU interval DP                                                            */
/* ------------------------------------------------------------------------- */
static Map DP[MAXN][MAXN];
static int g_track = 1;  /* default: require all four operators */
static int g_concat = 1; /* default: allow adjacent digits to be concatenated */
static int g_dig[MAXN];
static int g_n = 0;

static int64_t chunk_value_int(const int *dig, int i, int j)
{
    int64_t v = 0;
    for (int k = i; k <= j; k++) v = v * 10 + dig[k];
    return v;
}

static void dp_build(const int *dig, int n, int track, int concat, uint64_t *combos_out)
{
    uint64_t combos = 0;
    g_track = track;
    g_concat = concat;
    g_n = n;
    for (int i = 0; i < n; i++) g_dig[i] = dig[i];

    for (int len = 1; len <= n; len++) {
        for (int i = 0; i + len <= n; i++) {
            int j = i + len - 1;
            Map *M = &DP[i][j];
            M->slots = NULL; M->cap = M->used = 0;
            map_init(M, len == 1 ? 8 : 16);
            /* A contiguous block of digits can be used as one number. */
            if (concat || len == 1) {
                Frac v = frac_from_int(chunk_value_int(dig, i, j));
                map_add(M, &v, (uint16_t)1u); /* mask bit 0: no operator used */
            }
            if (len == 1) continue;
            for (int k = i; k < j; k++) {
                Map *A = &DP[i][k], *B = &DP[k + 1][j];
                for (size_t ia = 0; ia < A->cap; ia++) {
                    const Slot *sa = &A->slots[ia];
                    if (sa->den == 0) continue;
                    Frac fa = { sa->num, sa->den };
                    for (size_t ib = 0; ib < B->cap; ib++) {
                        const Slot *sb = &B->slots[ib];
                        if (sb->den == 0) continue;
                        Frac fb = { sb->num, sb->den };
                        combos++;
                        Frac r;
                        if (frac_add(fa, fb, &r)) {
                            uint16_t mm = track ? WITH_OP[0][merge_mask_bits(sa->masks, sb->masks)] : (uint16_t)1u;
                            map_add(M, &r, mm);
                        }
                        if (frac_sub(fa, fb, &r)) {
                            uint16_t mm = track ? WITH_OP[1][merge_mask_bits(sa->masks, sb->masks)] : (uint16_t)1u;
                            map_add(M, &r, mm);
                        }
                        if (frac_mul(fa, fb, &r)) {
                            uint16_t mm = track ? WITH_OP[2][merge_mask_bits(sa->masks, sb->masks)] : (uint16_t)1u;
                            map_add(M, &r, mm);
                        }
                        if (fb.n != 0 && frac_div(fa, fb, &r)) {
                            uint16_t mm = track ? WITH_OP[3][merge_mask_bits(sa->masks, sb->masks)] : (uint16_t)1u;
                            map_add(M, &r, mm);
                        }
                    }
                }
            }
        }
    }
    if (combos_out) *combos_out = combos;
}

static int reconstruct(int i, int j, Frac val, int want, char *out, size_t outsz);

static int try_build(int i, int j, int k, Frac fa, Frac fb, int opidx,
                     int want, char *out, size_t outsz)
{
    char lbuf[256], rbuf[256];
    static const char ops[4] = { '+', '-', '*', '/' };
    int opbit = 1 << opidx;
    Slot *sa = map_find(&DP[i][k], &fa);
    Slot *sb = map_find(&DP[k + 1][j], &fb);
    if (!sa || !sb) return 0;

    int ml, mr;
    if (!pick_masks(sa->masks, sb->masks, opbit, want, g_track, &ml, &mr)) return 0;
    if (!reconstruct(i, k, fa, ml, lbuf, sizeof(lbuf))) return 0;
    if (!reconstruct(k + 1, j, fb, mr, rbuf, sizeof(rbuf))) return 0;
    int nw = snprintf(out, outsz, "(%s%c%s)", lbuf, ops[opidx], rbuf);
    return nw > 0 && (size_t)nw < outsz;
}

static int reconstruct(int i, int j, Frac val, int want, char *out, size_t outsz)
{
    /* Base case: the whole interval is one concatenated number (zero operators). */
    if (g_concat && (!g_track || want == 0)) {
        int64_t cv = chunk_value_int(g_dig, i, j);
        if (val.d == 1 && val.n == cv) {
            if (j - i + 1 >= (int)outsz) return 0;
            int p = 0;
            for (int k = i; k <= j; k++) out[p++] = (char)('0' + g_dig[k]);
            out[p] = 0;
            return 1;
        }
    }
    if (i == j) {
        if (g_track && want != 0) return 0;
        return snprintf(out, outsz, "%d", (int)val.n) > 0;
    }

    for (int k = i; k < j; k++) {
        Map *A = &DP[i][k], *B = &DP[k + 1][j];

        for (size_t ia = 0; ia < A->cap; ia++) {
            const Slot *sa = &A->slots[ia];
            if (sa->den == 0) continue;
            Frac fa = { sa->num, sa->den };
            Frac fb;

            /* + : b = val - a */
            if (frac_sub(val, fa, &fb) && try_build(i, j, k, fa, fb, 0, want, out, outsz)) return 1;

            /* - : b = a - val */
            if (frac_sub(fa, val, &fb) && try_build(i, j, k, fa, fb, 1, want, out, outsz)) return 1;

            /* * */
            if (val.n == 0) {
                if (fa.n == 0) {
                    /* any b works */
                    for (size_t ib = 0; ib < B->cap; ib++) {
                        const Slot *sb = &B->slots[ib];
                        if (sb->den == 0) continue;
                        Frac b2 = { sb->num, sb->den };
                        if (try_build(i, j, k, fa, b2, 2, want, out, outsz)) return 1;
                    }
                } else {
                    fb = frac_from_int(0);
                    if (try_build(i, j, k, fa, fb, 2, want, out, outsz)) return 1;
                }
            } else if (fa.n != 0) {
                if (frac_div(val, fa, &fb) && try_build(i, j, k, fa, fb, 2, want, out, outsz)) return 1;
            }
        }

        /* / : a = val * b (iterate b, so b != 0) */
        for (size_t ib = 0; ib < B->cap; ib++) {
            const Slot *sb = &B->slots[ib];
            if (sb->den == 0) continue;
            Frac fb = { sb->num, sb->den };
            if (fb.n == 0) continue;
            Frac fa;
            if (frac_mul(val, fb, &fa) && try_build(i, j, k, fa, fb, 3, want, out, outsz)) return 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* exact evaluation / expression rendering from chunks + tree + ops           */
/* ------------------------------------------------------------------------- */
static int eval_tree_chunks(const int64_t *cvals, int m, const unsigned char *tokens,
                            uint32_t ops, int64_t target, int require_all,
                            Frac *value_out, uint32_t *used_out)
{
    Frac st[32];
    int sp = 0;
    uint32_t used = 0;
    uint32_t o = ops;
    for (int t = 0; t < 2 * m - 1; t++) {
        int tok = tokens[t];
        if (tok < 16) {
            st[sp++] = frac_from_int(cvals[tok]);
        } else {
            if (sp < 2) return 0;
            Frac b = st[--sp], a = st[--sp], r;
            int op = (int)(o & 3u); o >>= 2;
            used |= 1u << op;
            int ok = 0;
            switch (op) {
                case 0: ok = frac_add(a, b, &r); break;
                case 1: ok = frac_sub(a, b, &r); break;
                case 2: ok = frac_mul(a, b, &r); break;
                case 3: ok = frac_div(a, b, &r); break;
            }
            if (!ok) return 0;
            st[sp++] = r;
        }
    }
    if (sp != 1) return 0;
    if (require_all && used != 15u) return 0;
    Frac tgt = frac_from_int(target);
    if (!frac_eq(st[0], tgt)) return 0;
    if (value_out) *value_out = st[0];
    if (used_out) *used_out = used;
    return 1;
}

/* Number of parenthesis PAIRS needed when printing this tree in normal
   precedence/left-associativity notation (no outer parentheses).
   root precedence: atom = 3, additive (+,-) = 1, multiplicative (*,/) = 2. */
static int paren_pairs_count(const unsigned char *tokens, int m, uint32_t ops)
{
    unsigned char prec[10];
    int sp = 0;
    int pairs = 0;
    uint32_t o = ops;
    for (int t = 0; t < 2 * m - 1; t++) {
        int tok = tokens[t];
        if (tok < 16) {
            prec[sp++] = 3;
        } else {
            int op = (int)(o & 3u); o >>= 2;
            unsigned char rp = prec[--sp];
            unsigned char lp = prec[--sp];
            unsigned char pp = (op < 2) ? 1 : 2;
            if (lp < pp) pairs++;
            if (rp < pp || (rp == pp && (op == 1 || op == 3))) pairs++;
            prec[sp++] = pp;
        }
    }
    return pairs;
}

/* Render a tree using the minimum number of parentheses for that tree. */
static int render_tree_chunks(char cstrs[10][16], int m, const unsigned char *tokens,
                              uint32_t ops, char *out, size_t outsz)
{
    typedef struct { char s[256]; unsigned char prec; } RItem;
    RItem st[20];
    int sp = 0;
    uint32_t o = ops;
    static const char opch[4] = { '+', '-', '*', '/' };
    for (int t = 0; t < 2 * m - 1; t++) {
        int tok = tokens[t];
        if (tok < 16) {
            if (sp >= 20) return 0;
            snprintf(st[sp].s, sizeof(st[sp].s), "%s", cstrs[tok]);
            st[sp].prec = 3;
            sp++;
        } else {
            if (sp < 2) return 0;
            RItem right = st[--sp];
            RItem left = st[--sp];
            int op = (int)(o & 3u); o >>= 2;
            unsigned char pp = (op < 2) ? 1 : 2;
            char lbuf[280], rbuf[280], tmp[600];
            if (left.prec < pp)
                snprintf(lbuf, sizeof(lbuf), "(%s)", left.s);
            else
                snprintf(lbuf, sizeof(lbuf), "%s", left.s);
            if (right.prec < pp || (right.prec == pp && (op == 1 || op == 3)))
                snprintf(rbuf, sizeof(rbuf), "(%s)", right.s);
            else
                snprintf(rbuf, sizeof(rbuf), "%s", right.s);
            int nw = snprintf(tmp, sizeof(tmp), "%s%c%s", lbuf, opch[op], rbuf);
            if (nw < 0 || (size_t)nw >= sizeof(tmp) || sp >= 20) return 0;
            strcpy(st[sp].s, tmp);
            st[sp].prec = pp;
            sp++;
        }
    }
    if (sp != 1) return 0;
    if (strlen(st[0].s) >= outsz) return 0;
    strcpy(out, st[0].s);
    return 1;
}

/* Parse the fully parenthesized string produced by the CPU reconstructor and
   rewrite it with the minimum number of parentheses for that same tree. */
typedef struct PNode {
    int op; /* -1 = leaf, else 0..3 */
    char leaf[16];
    struct PNode *l, *r;
} PNode;

static PNode *parse_full_expr(const char **pp, PNode *pool, int *pool_used)
{
    if (**pp == '(') {
        (*pp)++;
        PNode *l = parse_full_expr(pp, pool, pool_used);
        if (!l || **pp == 0) return NULL;
        char ch = *(*pp)++;
        int op = (ch == '+') ? 0 : (ch == '-') ? 1 : (ch == '*') ? 2 : (ch == '/') ? 3 : -1;
        if (op < 0) return NULL;
        PNode *r = parse_full_expr(pp, pool, pool_used);
        if (!r || **pp != ')') return NULL;
        (*pp)++;
        if (*pool_used >= 60) return NULL;
        PNode *n = &pool[(*pool_used)++];
        n->op = op; n->l = l; n->r = r; n->leaf[0] = 0;
        return n;
    }
    if (**pp < '0' || **pp > '9') return NULL;
    int len = 0;
    while (**pp >= '0' && **pp <= '9' && len < 15) {
        pool[*pool_used].leaf[len++] = *(*pp)++;
    }
    pool[*pool_used].leaf[len] = 0;
    PNode *n = &pool[(*pool_used)++];
    n->op = -1; n->l = n->r = NULL;
    return n;
}

static int render_node_min(const PNode *n, char *out, size_t outsz)
{
    if (n->op < 0) {
        if (strlen(n->leaf) >= outsz) return 0;
        strcpy(out, n->leaf);
        return 1;
    }
    char lb[256], rb[256], full[600];
    if (!render_node_min(n->l, lb, sizeof(lb))) return 0;
    if (!render_node_min(n->r, rb, sizeof(rb))) return 0;
    int lp = (n->l->op < 0) ? 3 : ((n->l->op < 2) ? 1 : 2);
    int rp = (n->r->op < 0) ? 3 : ((n->r->op < 2) ? 1 : 2);
    int pp = (n->op < 2) ? 1 : 2;
    static const char opch[4] = { '+', '-', '*', '/' };
    int nw = snprintf(full, sizeof(full), "%s%s%s%c%s%s%s",
                      (lp < pp) ? "(" : "", lb, (lp < pp) ? ")" : "",
                      opch[n->op],
                      (rp < pp || (rp == pp && (n->op == 1 || n->op == 3))) ? "(" : "",
                      rb,
                      (rp < pp || (rp == pp && (n->op == 1 || n->op == 3))) ? ")" : "");
    if (nw < 0 || (size_t)nw >= sizeof(full) || (size_t)nw >= outsz) return 0;
    strcpy(out, full);
    return 1;
}

static int minimize_paren_string(const char *full, char *out, size_t outsz)
{
    PNode pool[64];
    int used = 0;
    const char *p = full;
    PNode *root = parse_full_expr(&p, pool, &used);
    if (!root || *p != 0) return 0;
    return render_node_min(root, out, outsz);
}

static void expr_symbol_stats(const char *expr, int *paren_pairs, int *op_count)
{
    int pp = 0, oc = 0;
    for (const char *q = expr; *q; q++) {
        if (*q == '(') pp++;
        else if (*q == '+' || *q == '-' || *q == '*' || *q == '/') oc++;
    }
    if (paren_pairs) *paren_pairs = pp;
    if (op_count) *op_count = oc;
}

/* ------------------------------------------------------------------------- */
/* Cost-optimal CPU DP                                                        */
/* State: value -> Pareto set of (operator mask, root precedence, cost),      */
/* where cost = (parenthesis pairs << 5) | operator count.  Higher root       */
/* precedence is always at least as good as a lower one when embedded in a    */
/* parent expression, and a used-operator superset is at least as good as a    */
/* subset for satisfying "all four operators".                                */
/* ------------------------------------------------------------------------- */
typedef struct {
    uint8_t key;    /* (mask << 2) | precedence; precedence: 1=add, 2=mul, 3=atom */
    uint16_t cost;  /* (paren pairs << 5) | operator count */
} CEnt;

typedef struct {
    int64_t num, den;
    uint32_t off;   /* offset of this value's entries in CMap.ents */
    uint16_t count;
    uint16_t cap;   /* allocated entry capacity at off */
} CSlot;

typedef struct {
    CSlot *slots;
    size_t cap, used;
    CEnt *ents;
    size_t nent, ecap;
} CMap;

static CMap CDP[MAXN][MAXN];

static void cmap_init(CMap *m, size_t cap)
{
    if (cap < 8) cap = 8;
    m->cap = cap; m->used = 0;
    m->slots = (CSlot *)calloc(cap, sizeof(CSlot));
    if (!m->slots) { fprintf(stderr, "out of memory\n"); exit(2); }
    m->ents = NULL; m->nent = 0; m->ecap = 0;
}

static void cmap_free(CMap *m)
{
    free(m->slots);
    free(m->ents);
    m->slots = NULL; m->ents = NULL;
    m->cap = m->used = m->nent = m->ecap = 0;
}

static void cmap_grow(CMap *m)
{
    size_t oldcap = m->cap;
    CSlot *old = m->slots;
    size_t newcap = oldcap ? oldcap * 2 : 8;
    m->slots = (CSlot *)calloc(newcap, sizeof(CSlot));
    if (!m->slots) { fprintf(stderr, "out of memory\n"); exit(2); }
    m->cap = newcap;
    m->used = 0;
    for (size_t i = 0; i < oldcap; i++) {
        if (old[i].den == 0) continue;
        size_t mask = newcap - 1;
        size_t pos = (size_t)hash_frac(old[i].num, old[i].den) & mask;
        while (m->slots[pos].den != 0) pos = (pos + 1) & mask;
        m->slots[pos] = old[i];
        m->used++;
    }
    free(old);
}

static CSlot *cmap_find(CMap *m, const Frac *v)
{
    if (!m->cap) return NULL;
    size_t mask = m->cap - 1;
    size_t pos = (size_t)hash_frac(v->n, v->d) & mask;
    for (;;) {
        CSlot *s = &m->slots[pos];
        if (s->den == 0) return NULL;
        if (s->num == v->n && s->den == v->d) return s;
        pos = (pos + 1) & mask;
    }
}

static CSlot *cmap_slot(CMap *m, const Frac *v)
{
    if ((m->used + 1) * 10 >= m->cap * 7) cmap_grow(m);
    size_t mask = m->cap - 1;
    size_t pos = (size_t)hash_frac(v->n, v->d) & mask;
    for (;;) {
        CSlot *s = &m->slots[pos];
        if (s->den == 0) {
            s->num = v->n; s->den = v->d;
            s->off = 0; s->count = 0; s->cap = 0;
            m->used++;
            return s;
        }
        if (s->num == v->n && s->den == v->d) return s;
        pos = (pos + 1) & mask;
    }
}

static void cmap_add(CMap *m, const Frac *v, uint8_t mask, uint8_t prec, uint16_t cost)
{
    CSlot *s = cmap_slot(m, v);
    uint8_t key = (uint8_t)((mask << 2) | prec);

    for (uint16_t q = 0; q < s->count; q++) {
        const CEnt *e = &m->ents[s->off + q];
        int em = e->key >> 2, ep = e->key & 3;
        if ((em & mask) == mask && ep >= prec && e->cost <= cost) return;
    }

    uint16_t q = 0;
    while (q < s->count) {
        const CEnt *e = &m->ents[s->off + q];
        int em = e->key >> 2, ep = e->key & 3;
        if ((mask & em) == em && prec >= ep && cost <= e->cost) {
            s->count--;
            m->ents[s->off + q] = m->ents[s->off + s->count];
        } else {
            q++;
        }
    }

    if (s->count == s->cap) {
        uint16_t newcap = s->cap ? (uint16_t)(s->cap * 2) : (uint16_t)2;
        if (m->nent + newcap > m->ecap) {
            size_t nc = m->ecap ? m->ecap : 16;
            while (nc < m->nent + newcap) nc *= 2;
            CEnt *ne = (CEnt *)realloc(m->ents, nc * sizeof(CEnt));
            if (!ne) { fprintf(stderr, "out of memory\n"); exit(2); }
            m->ents = ne; m->ecap = nc;
        }
        uint32_t newoff = (uint32_t)m->nent;
        if (s->count > 0)
            memcpy(&m->ents[newoff], &m->ents[s->off], (size_t)s->count * sizeof(CEnt));
        m->nent += newcap;
        s->off = newoff;
        s->cap = newcap;
    }
    m->ents[s->off + s->count].key = key;
    m->ents[s->off + s->count].cost = cost;
    s->count++;
}

static int dp_build_cost_interval(const int *dig, int track, int concat,
                                  int i, int j, uint64_t *combos_out)
{
    int len = j - i + 1;
    CMap *M = &CDP[i][j];
    uint64_t combos = 0;
    cmap_init(M, len == 1 ? 8 : 16);
    if (concat || len == 1) {
        Frac v = frac_from_int(chunk_value_int(dig, i, j));
        cmap_add(M, &v, 0, 3, 0);
    }
    if (len == 1) {
        if (combos_out) *combos_out = 0;
        return 1;
    }
    for (int k = i; k < j; k++) {
        CMap *A = &CDP[i][k], *B = &CDP[k + 1][j];
        for (size_t ia = 0; ia < A->cap; ia++) {
            CSlot *sa = &A->slots[ia];
            if (sa->den == 0) continue;
            Frac fa = { sa->num, sa->den };
            for (size_t ib = 0; ib < B->cap; ib++) {
                CSlot *sb = &B->slots[ib];
                if (sb->den == 0) continue;
                Frac fb = { sb->num, sb->den };
                combos++;
                if ((combos & 1023u) == 0u && g_cpu_abort) {
                    if (combos_out) *combos_out = combos;
                    return 0;
                }
                for (int op = 0; op < 4; op++) {
                    Frac r; int ok = 0;
                    switch (op) {
                        case 0: ok = frac_add(fa, fb, &r); break;
                        case 1: ok = frac_sub(fa, fb, &r); break;
                        case 2: ok = frac_mul(fa, fb, &r); break;
                        case 3: ok = frac_div(fa, fb, &r); break;
                    }
                    if (!ok) continue;
                    uint8_t pp = (op < 2) ? 1u : 2u;
                    uint8_t am[16], bm[16];
                    uint16_t av[16], bv[16];
                    int na = 0, nb = 0;
                    const CEnt *ea = &A->ents[sa->off];
                    for (int q = 0; q < sa->count; q++) {
                        int prec = ea[q].key & 3;
                        uint8_t mask = (uint8_t)(ea[q].key >> 2);
                        uint16_t c = (uint16_t)(ea[q].cost +
                                      ((prec < (int)pp) ? (1u << 5) : 0u));
                        int f = -1;
                        for (int z = 0; z < na; z++) if (am[z] == mask) { f = z; break; }
                        if (f < 0) { am[na] = mask; av[na] = c; na++; }
                        else if (c < av[f]) av[f] = c;
                    }
                    const CEnt *eb = &B->ents[sb->off];
                    for (int q = 0; q < sb->count; q++) {
                        int prec = eb[q].key & 3;
                        uint8_t mask = (uint8_t)(eb[q].key >> 2);
                        int extra = (prec < (int)pp) ||
                                    (prec == (int)pp && (op == 1 || op == 3));
                        uint16_t c = (uint16_t)(eb[q].cost + (extra ? (1u << 5) : 0u));
                        int f = -1;
                        for (int z = 0; z < nb; z++) if (bm[z] == mask) { f = z; break; }
                        if (f < 0) { bm[nb] = mask; bv[nb] = c; nb++; }
                        else if (c < bv[f]) bv[f] = c;
                    }
                    for (int x = 0; x < na; x++) {
                        for (int y = 0; y < nb; y++) {
                            uint8_t rm = (uint8_t)(am[x] | bm[y] |
                                         (track ? (1u << op) : 0u));
                            uint16_t total = (uint16_t)(av[x] + bv[y] + 1u);
                            cmap_add(M, &r, rm, pp, total);
                        }
                    }
                }
            }
        }
    }
    if (combos_out) *combos_out = combos;
    return 1;
}

#ifdef _WIN32
typedef struct {
    const int *dig;
    int track, concat, len, nint;
    volatile LONG next;
} DpLenCtx;

typedef struct {
    DpLenCtx *ctx;
    uint64_t combos;
    int ok;
} DpLenArg;

static DWORD WINAPI dp_len_thread_proc(LPVOID param)
{
    DpLenArg *a = (DpLenArg *)param;
    DpLenCtx *c = a->ctx;
    uint64_t total = 0;
    int ok = 1;
    for (;;) {
        if (g_cpu_abort) { ok = 0; break; }
        LONG idx = InterlockedIncrement(&c->next) - 1;
        if (idx >= c->nint) break;
        uint64_t combos = 0;
        if (!dp_build_cost_interval(c->dig, c->track, c->concat,
                                    (int)idx, (int)idx + c->len - 1, &combos)) {
            ok = 0;
            total += combos;
            break;
        }
        total += combos;
    }
    a->combos = total;
    a->ok = ok;
    return 0;
}
#endif

static int dp_build_cost(const int *dig, int n, int track, int concat, int max_len,
                         uint64_t *combos_out)
{
    uint64_t combos = 0;
    if (max_len > n) max_len = n;
    g_track = track;
    g_concat = concat;
    g_n = n;
    for (int i = 0; i < n; i++) g_dig[i] = dig[i];

    for (int len = 1; len <= max_len; len++) {
        int nint = n - len + 1;
#ifdef _WIN32
        int want = cpu_worker_count();
        if (want > nint) want = nint;
        if (n >= 9 && len >= n - 3 && nint > 1 && want > 1) {
            DpLenCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.dig = dig;
            ctx.track = track;
            ctx.concat = concat;
            ctx.len = len;
            ctx.nint = nint;
            ctx.next = 0;
            DpLenArg args[MAX_CPU_THREADS];
            HANDLE handles[MAX_CPU_THREADS];
            int made = 0;
            for (int t = 0; t < want - 1; t++) {
                args[made].ctx = &ctx;
                args[made].combos = 0;
                args[made].ok = 1;
                HANDLE h = CreateThread(NULL, 0, dp_len_thread_proc, &args[made], 0, NULL);
                if (h) handles[made++] = h;
            }
            int mainok = 1;
            uint64_t maincombos = 0;
            for (;;) {
                if (g_cpu_abort) { mainok = 0; break; }
                LONG idx = InterlockedIncrement(&ctx.next) - 1;
                if (idx >= nint) break;
                uint64_t c = 0;
                if (!dp_build_cost_interval(dig, track, concat,
                                            (int)idx, (int)idx + len - 1, &c)) {
                    mainok = 0;
                    maincombos += c;
                    break;
                }
                maincombos += c;
            }
            if (made > 0)
                WaitForMultipleObjects((DWORD)made, handles, TRUE, INFINITE);
            for (int t = 0; t < made; t++) CloseHandle(handles[t]);
            combos += maincombos;
            int okall = mainok;
            for (int t = 0; t < made; t++) {
                combos += args[t].combos;
                if (!args[t].ok) okall = 0;
            }
            if (!okall || g_cpu_abort) {
                if (combos_out) *combos_out = combos;
                return 0;
            }
            continue;
        }
#endif
        for (int i = 0; i < nint; i++) {
            uint64_t c = 0;
            if (!dp_build_cost_interval(dig, track, concat, i, i + len - 1, &c)) {
                if (combos_out) *combos_out = combos + c;
                return 0;
            }
            combos += c;
        }
    }
    if (combos_out) *combos_out = combos;
    return 1;
}

static int reconstruct_cost(int i, int j, Frac val, uint8_t mask, uint8_t prec,
                            uint16_t cost, char *out, size_t outsz);

static int try_cost_pair(int i, int j, int k, Frac fa, Frac fb, int op,
                         uint8_t mask, uint8_t prec, uint16_t cost,
                         char *out, size_t outsz)
{
    CMap *A = &CDP[i][k], *B = &CDP[k + 1][j];
    CSlot *sa = cmap_find(A, &fa);
    CSlot *sb = cmap_find(B, &fb);
    if (!sa || !sb) return 0;

    uint8_t pp = (op < 2) ? 1u : 2u;
    uint8_t opbit = g_track ? (uint8_t)(1u << op) : 0u;
    const CEnt *ea = &A->ents[sa->off];
    const CEnt *eb = &B->ents[sb->off];
    static const char ops[4] = { '+', '-', '*', '/' };

    for (int qa = 0; qa < sa->count; qa++) {
        int precA = ea[qa].key & 3;
        uint8_t maskA = (uint8_t)(ea[qa].key >> 2);
        uint16_t costA = (uint16_t)(ea[qa].cost +
                          ((precA < (int)pp) ? (1u << 5) : 0u));
        if (costA > cost) continue;
        for (int qb = 0; qb < sb->count; qb++) {
            int precB = eb[qb].key & 3;
            uint8_t maskB = (uint8_t)(eb[qb].key >> 2);
            if ((uint8_t)(maskA | maskB | opbit) != mask) continue;
            int extra = (precB < (int)pp) ||
                        (precB == (int)pp && (op == 1 || op == 3));
            uint16_t costB = (uint16_t)(eb[qb].cost + (extra ? (1u << 5) : 0u));
            if ((uint16_t)(costA + costB + 1u) != cost) continue;
            if (pp != prec) continue;

            char lbuf[256], rbuf[256];
            if (!reconstruct_cost(i, k, fa, maskA, (uint8_t)precA, ea[qa].cost,
                                  lbuf, sizeof(lbuf))) continue;
            if (!reconstruct_cost(k + 1, j, fb, maskB, (uint8_t)precB, eb[qb].cost,
                                  rbuf, sizeof(rbuf))) continue;
            int nw = snprintf(out, outsz, "(%s%c%s)", lbuf, ops[op], rbuf);
            return nw > 0 && (size_t)nw < outsz;
        }
    }
    return 0;
}

static int reconstruct_cost(int i, int j, Frac val, uint8_t mask, uint8_t prec,
                            uint16_t cost, char *out, size_t outsz)
{
    if (g_cpu_abort) return 0;
    if ((g_concat || i == j) && mask == 0 && prec == 3 && cost == 0) {
        int64_t cv = chunk_value_int(g_dig, i, j);
        if (val.d == 1 && val.n == cv) {
            if (j - i + 1 >= (int)outsz) return 0;
            int p = 0;
            for (int k = i; k <= j; k++) out[p++] = (char)('0' + g_dig[k]);
            out[p] = 0;
            return 1;
        }
    }
    if (i == j) return 0;

    for (int k = i; k < j; k++) {
        if (g_cpu_abort) return 0;
        CMap *A = &CDP[i][k], *B = &CDP[k + 1][j];
        for (int op = 0; op < 4; op++) {
            uint8_t pp = (op < 2) ? 1u : 2u;
            if (pp != prec) continue;

            if (op == 0 || op == 1) {
                for (size_t ia = 0; ia < A->cap; ia++) {
                    const CSlot *sa = &A->slots[ia];
                    if (sa->den == 0) continue;
                    Frac fa = { sa->num, sa->den }, fb;
                    int ok = (op == 0) ? frac_sub(val, fa, &fb)
                                       : frac_sub(fa, val, &fb);
                    if (ok && try_cost_pair(i, j, k, fa, fb, op, mask, prec, cost,
                                            out, outsz)) return 1;
                }
            } else if (op == 2) {
                for (size_t ia = 0; ia < A->cap; ia++) {
                    const CSlot *sa = &A->slots[ia];
                    if (sa->den == 0) continue;
                    Frac fa = { sa->num, sa->den }, fb;
                    if (val.n == 0) {
                        if (fa.n == 0) {
                            for (size_t ib = 0; ib < B->cap; ib++) {
                                const CSlot *sb = &B->slots[ib];
                                if (sb->den == 0) continue;
                                Frac b2 = { sb->num, sb->den };
                                if (try_cost_pair(i, j, k, fa, b2, op, mask, prec, cost,
                                                  out, outsz)) return 1;
                            }
                        } else {
                            fb = frac_from_int(0);
                            if (try_cost_pair(i, j, k, fa, fb, op, mask, prec, cost,
                                              out, outsz)) return 1;
                        }
                    } else if (fa.n != 0) {
                        if (frac_div(val, fa, &fb) &&
                            try_cost_pair(i, j, k, fa, fb, op, mask, prec, cost,
                                          out, outsz)) return 1;
                    }
                }
            } else {
                for (size_t ib = 0; ib < B->cap; ib++) {
                    const CSlot *sb = &B->slots[ib];
                    if (sb->den == 0) continue;
                    Frac fb = { sb->num, sb->den };
                    if (fb.n == 0) continue;
                    Frac fa;
                    if (frac_mul(val, fb, &fa) &&
                        try_cost_pair(i, j, k, fa, fb, op, mask, prec, cost,
                                      out, outsz)) return 1;
                }
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Root-only cost search: the last interval [0,n-1] never needs a full value  */
/* map, only the best way to combine two already-built child intervals.       */
/* ------------------------------------------------------------------------- */
typedef struct {
    int valid;
    uint16_t cost;
    uint8_t mask, prec;
    int split, op;
    Frac fa, fb;
    uint8_t maskA, precA, maskB, precB;
    uint16_t costA, costB;
} RootBest;

static void root_try_pair(const CMap *A, const CSlot *sa, const CMap *B, const CSlot *sb,
                          int split, int op, int track, Frac fa, Frac fb, RootBest *best)
{
    const CEnt *ea = &A->ents[sa->off];
    const CEnt *eb = &B->ents[sb->off];
    int pp = (op < 2) ? 1 : 2;
    for (int qa = 0; qa < sa->count; qa++) {
        int precA = ea[qa].key & 3;
        uint16_t ca = (uint16_t)(ea[qa].cost + ((precA < pp) ? (1u << 5) : 0u));
        for (int qb = 0; qb < sb->count; qb++) {
            int precB = eb[qb].key & 3;
            uint8_t rm = (uint8_t)((ea[qa].key >> 2) | (eb[qb].key >> 2) |
                          (track ? (1u << op) : 0u));
            if (track && rm != 15u) continue;
            uint16_t cb = (uint16_t)(eb[qb].cost +
                          (((precB < pp) || (precB == pp && (op == 1 || op == 3)))
                           ? (1u << 5) : 0u));
            uint16_t total = (uint16_t)(ca + cb + 1u);
            if (!best->valid || total < best->cost) {
                best->valid = 1;
                best->cost = total;
                best->mask = rm;
                best->prec = (uint8_t)pp;
                best->split = split;
                best->op = op;
                best->fa = fa;
                best->fb = fb;
                best->maskA = (uint8_t)(ea[qa].key >> 2);
                best->precA = (uint8_t)precA;
                best->costA = ea[qa].cost;
                best->maskB = (uint8_t)(eb[qb].key >> 2);
                best->precB = (uint8_t)precB;
                best->costB = eb[qb].cost;
            }
        }
    }
}

static void root_scan_kop(int n, int64_t target, int track, int split, int op,
                          size_t start, size_t end, RootBest *best)
{
    CMap *A = &CDP[0][split];
    CMap *B = &CDP[split + 1][n - 1];
    Frac tf = frac_from_int(target);
    if (op <= 2) {
        if (end > A->cap) end = A->cap;
        for (size_t ia = start; ia < end; ia++) {
            if (g_cpu_abort) return;
            const CSlot *sa = &A->slots[ia];
            if (sa->den == 0) continue;
            Frac fa = { sa->num, sa->den };
            if (op == 0) {
                Frac fb;
                if (!frac_sub(tf, fa, &fb)) continue;
                const CSlot *sb = cmap_find(B, &fb);
                if (sb) root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
            } else if (op == 1) {
                Frac fb;
                if (!frac_sub(fa, tf, &fb)) continue;
                const CSlot *sb = cmap_find(B, &fb);
                if (sb) root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
            } else if (tf.n == 0) {
                if (fa.n == 0) {
                    for (size_t ib = 0; ib < B->cap; ib++) {
                        if (g_cpu_abort) return;
                        const CSlot *sb = &B->slots[ib];
                        if (sb->den == 0) continue;
                        Frac fb = { sb->num, sb->den };
                        root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
                    }
                } else {
                    Frac fb = frac_from_int(0);
                    const CSlot *sb = cmap_find(B, &fb);
                    if (sb) root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
                }
            } else if (fa.n != 0) {
                Frac fb;
                if (frac_div(tf, fa, &fb)) {
                    const CSlot *sb = cmap_find(B, &fb);
                    if (sb) root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
                }
            }
        }
    } else {
        if (end > B->cap) end = B->cap;
        for (size_t ib = start; ib < end; ib++) {
            if (g_cpu_abort) return;
            const CSlot *sb = &B->slots[ib];
            if (sb->den == 0) continue;
            Frac fb = { sb->num, sb->den };
            if (fb.n == 0) continue;
            Frac fa;
            if (!frac_mul(tf, fb, &fa)) continue;
            const CSlot *sa = cmap_find(A, &fa);
            if (sa) root_try_pair(A, sa, B, sb, split, op, track, fa, fb, best);
        }
    }
}

typedef struct {
    int split, op;
    size_t start, end;
} RootTask;

#ifdef _WIN32
typedef struct {
    int n, track;
    int64_t target;
    RootTask *tasks;
    int ntasks;
    volatile LONG next;
    RootBest *results;
} RootCtx;

typedef struct {
    RootCtx *ctx;
    int idx;
} RootThreadArg;

static DWORD WINAPI root_thread_proc(LPVOID param)
{
    RootThreadArg *a = (RootThreadArg *)param;
    RootCtx *c = a->ctx;
    RootBest local;
    memset(&local, 0, sizeof(local));
    for (;;) {
        if (g_cpu_abort) break;
        LONG t = InterlockedIncrement(&c->next) - 1;
        if (t >= c->ntasks) break;
        RootTask *task = &c->tasks[t];
        root_scan_kop(c->n, c->target, c->track, task->split, task->op,
                      task->start, task->end, &local);
    }
    c->results[a->idx] = local;
    return 0;
}
#endif

static void root_find_best(int n, int64_t target, int track, RootBest *best)
{
    memset(best, 0, sizeof(*best));
    if (n < 2) return;

#ifdef _WIN32
    const size_t CHUNK = 32768u;
    int want = cpu_worker_count();
    size_t ntasks = 0, totalcap = 0;
    for (int split = 0; split < n - 1; split++) {
        size_t ca = CDP[0][split].cap;
        size_t cb = CDP[split + 1][n - 1].cap;
        if (ca) ntasks += 3u * ((ca + CHUNK - 1u) / CHUNK);
        if (cb) ntasks += (cb + CHUNK - 1u) / CHUNK;
        totalcap += 3u * ca + cb;
    }
    if (ntasks == 0) return;
    if (want > 1 && totalcap >= 100000u) {
        RootTask *tasks = (RootTask *)malloc(ntasks * sizeof(RootTask));
        if (tasks) {
            size_t ti = 0;
            for (int split = 0; split < n - 1; split++) {
                size_t ca = CDP[0][split].cap;
                size_t cb = CDP[split + 1][n - 1].cap;
                for (int op = 0; op < 3; op++) {
                    for (size_t s = 0; s < ca; s += CHUNK) {
                        size_t e = s + CHUNK;
                        if (e > ca) e = ca;
                        tasks[ti].split = split;
                        tasks[ti].op = op;
                        tasks[ti].start = s;
                        tasks[ti].end = e;
                        ti++;
                    }
                }
                for (size_t s = 0; s < cb; s += CHUNK) {
                    size_t e = s + CHUNK;
                    if (e > cb) e = cb;
                    tasks[ti].split = split;
                    tasks[ti].op = 3;
                    tasks[ti].start = s;
                    tasks[ti].end = e;
                    ti++;
                }
            }
            if (want > (int)ntasks) want = (int)ntasks;
            RootBest *results = (RootBest *)calloc((size_t)want, sizeof(RootBest));
            RootThreadArg *args = (RootThreadArg *)calloc((size_t)(want > 1 ? want - 1 : 1),
                                                          sizeof(RootThreadArg));
            HANDLE *handles = (HANDLE *)calloc((size_t)(want > 1 ? want - 1 : 1),
                                               sizeof(HANDLE));
            if (results && args && handles) {
                RootCtx ctx;
                memset(&ctx, 0, sizeof(ctx));
                ctx.n = n;
                ctx.track = track;
                ctx.target = target;
                ctx.tasks = tasks;
                ctx.ntasks = (int)ntasks;
                ctx.next = 0;
                ctx.results = results;
                int created = 0;
                for (int i = 0; i < want - 1; i++) {
                    args[created].ctx = &ctx;
                    args[created].idx = created;
                    HANDLE h = CreateThread(NULL, 0, root_thread_proc, &args[created], 0, NULL);
                    if (h) handles[created++] = h;
                }
                RootBest mainbest;
                memset(&mainbest, 0, sizeof(mainbest));
                for (;;) {
                    if (g_cpu_abort) break;
                    LONG t = InterlockedIncrement(&ctx.next) - 1;
                    if (t >= ctx.ntasks) break;
                    RootTask *task = &tasks[t];
                    root_scan_kop(n, target, track, task->split, task->op,
                                  task->start, task->end, &mainbest);
                }
                results[want - 1] = mainbest;
                if (created > 0)
                    WaitForMultipleObjects((DWORD)created, handles, TRUE, INFINITE);
                for (int i = 0; i < created; i++) CloseHandle(handles[i]);
                for (int i = 0; i < created; i++) {
                    if (results[i].valid && (!best->valid || results[i].cost < best->cost))
                        *best = results[i];
                }
                if (results[want - 1].valid &&
                    (!best->valid || results[want - 1].cost < best->cost))
                    *best = results[want - 1];
                free(results);
                free(args);
                free(handles);
                free(tasks);
                return;
            }
            free(results);
            free(args);
            free(handles);
        }
        free(tasks);
    }
#endif

    for (int split = 0; split < n - 1; split++) {
        for (int op = 0; op < 4; op++) {
            size_t cap = (op == 3) ? CDP[split + 1][n - 1].cap : CDP[0][split].cap;
            root_scan_kop(n, target, track, split, op, 0, cap, best);
            if (g_cpu_abort) return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* RPN tree table generation for n digits                                    */
/* Each tree is 2n-1 bytes, padded to stride MAXTOK=19.                       */
/* Leaf token = digit index (0..9), operator token = 16.                     */
/* ------------------------------------------------------------------------- */
typedef struct { unsigned char (*tok)[MAXTOK]; int count; int cap; } TreeList;

static void tl_init(TreeList *t) { t->tok = NULL; t->count = t->cap = 0; }

static void tl_push(TreeList *t, const unsigned char *buf, int len)
{
    if (t->count == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 8;
        t->tok = (unsigned char (*)[MAXTOK])realloc(t->tok, (size_t)t->cap * MAXTOK);
        if (!t->tok) { fprintf(stderr, "out of memory (trees)\n"); exit(2); }
    }
    memset(t->tok[t->count], 0, MAXTOK);
    memcpy(t->tok[t->count], buf, (size_t)len);
    t->count++;
}

static int build_all_trees(int n, unsigned char (**out_trees)[MAXTOK])
{
    TreeList T[MAXN][MAXN];
    memset(T, 0, sizeof(T));
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) tl_init(&T[i][j]);

    for (int i = 0; i < n; i++) {
        unsigned char one[MAXTOK];
        memset(one, 0, sizeof(one));
        one[0] = (unsigned char)i;
        tl_push(&T[i][i], one, 1);
    }
    for (int len = 2; len <= n; len++) {
        for (int i = 0; i + len <= n; i++) {
            int j = i + len - 1;
            for (int k = i; k < j; k++) {
                int la = 2 * (k - i + 1) - 1;
                int lb = 2 * (j - k) - 1;
                TreeList *A = &T[i][k], *B = &T[k + 1][j];
                for (int ia = 0; ia < A->count; ia++) {
                    for (int ib = 0; ib < B->count; ib++) {
                        unsigned char buf[MAXTOK];
                        memcpy(buf, A->tok[ia], (size_t)la);
                        memcpy(buf + la, B->tok[ib], (size_t)lb);
                        buf[la + lb] = 16;
                        tl_push(&T[i][j], buf, la + lb + 1);
                    }
                }
            }
        }
    }

    int cnt = T[0][n - 1].count;
    unsigned char (*trees)[MAXTOK] = T[0][n - 1].tok;
    /* Steal the top list; free all others. */
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            if (!(i == 0 && j == n - 1)) free(T[i][j].tok);
        }
    }
    *out_trees = trees;
    return cnt;
}

/* ------------------------------------------------------------------------- */
/* OpenCL dynamic loader + GPU scanner                                        */
/* ------------------------------------------------------------------------- */
typedef int32_t  cl_int;
typedef uint32_t cl_uint;
typedef uint64_t cl_ulong;
typedef int64_t  cl_long;
typedef void    *cl_platform_id;
typedef void    *cl_device_id;
typedef void    *cl_context;
typedef void    *cl_command_queue;
typedef void    *cl_program;
typedef void    *cl_kernel;
typedef void    *cl_mem;
typedef uint64_t cl_bitfield;
typedef cl_bitfield cl_device_type;
typedef cl_bitfield cl_mem_flags;
typedef cl_bitfield cl_command_queue_properties;

#define CL_SUCCESS 0
#define CL_DEVICE_NOT_FOUND -1
#define CL_TRUE 1
#define CL_FALSE 0
#define CL_DEVICE_TYPE_GPU 0x4
#define CL_DEVICE_TYPE_ALL 0xFFFFFFFF
#define CL_DEVICE_TYPE 0x1000
#define CL_DEVICE_NAME 0x102B
#define CL_DEVICE_VENDOR 0x102C
#define CL_DEVICE_MAX_COMPUTE_UNITS 0x1002
#define CL_DEVICE_GLOBAL_MEM_SIZE 0x101F
#define CL_DEVICE_MAX_MEM_ALLOC_SIZE 0x1010
#define CL_DEVICE_AVAILABLE 0x1027
#define CL_DEVICE_COMPILER_AVAILABLE 0x1028
#define CL_MEM_READ_WRITE (1u << 0)
#define CL_MEM_READ_ONLY  (1u << 2)
#define CL_MEM_COPY_HOST_PTR (1u << 5)
#define CL_PROGRAM_BUILD_LOG 0x1183

#ifdef _WIN32
static HMODULE g_cl_lib;
#  define CL_API WINAPI
#else
static void *g_cl_lib;
#  define CL_API
#endif

static cl_int (CL_API *p_clGetPlatformIDs)(cl_uint, cl_platform_id *, cl_uint *);
static cl_int (CL_API *p_clGetPlatformInfo)(cl_platform_id, cl_uint, size_t, void *, size_t *);
static cl_int (CL_API *p_clGetDeviceIDs)(cl_platform_id, cl_device_type, cl_uint, cl_device_id *, cl_uint *);
static cl_int (CL_API *p_clGetDeviceInfo)(cl_device_id, cl_uint, size_t, void *, size_t *);
static cl_context (CL_API *p_clCreateContext)(const intptr_t *, cl_uint, const cl_device_id *, void (CL_API *)(const char *, const void *, size_t, void *), void *, cl_int *);
static cl_command_queue (CL_API *p_clCreateCommandQueue)(cl_context, cl_device_id, cl_command_queue_properties, cl_int *);
static cl_program (CL_API *p_clCreateProgramWithSource)(cl_context, cl_uint, const char **, const size_t *, cl_int *);
static cl_int (CL_API *p_clBuildProgram)(cl_program, cl_uint, const cl_device_id *, const char *, void (CL_API *)(cl_program, void *), void *);
static cl_int (CL_API *p_clGetProgramBuildInfo)(cl_program, cl_device_id, cl_uint, size_t, void *, size_t *);
static cl_kernel (CL_API *p_clCreateKernel)(cl_program, const char *, cl_int *);
static cl_int (CL_API *p_clSetKernelArg)(cl_kernel, cl_uint, size_t, const void *);
static cl_mem (CL_API *p_clCreateBuffer)(cl_context, cl_mem_flags, size_t, void *, cl_int *);
static cl_int (CL_API *p_clEnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t, const void *, cl_uint, const void *, void *);
static cl_int (CL_API *p_clEnqueueReadBuffer)(cl_command_queue, cl_mem, cl_uint, size_t, size_t, void *, cl_uint, const void *, void *);
static cl_int (CL_API *p_clEnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t *, const size_t *, const size_t *, cl_uint, const void *, void *);
static cl_int (CL_API *p_clFinish)(cl_command_queue);
static cl_int (CL_API *p_clReleaseMemObject)(cl_mem);
static cl_int (CL_API *p_clReleaseKernel)(cl_kernel);
static cl_int (CL_API *p_clReleaseProgram)(cl_program);
static cl_int (CL_API *p_clReleaseCommandQueue)(cl_command_queue);
static cl_int (CL_API *p_clReleaseContext)(cl_context);

#ifdef _WIN32
static void *cl_symbol(const char *name)
{
    FARPROC p = GetProcAddress(g_cl_lib, name);
    return (void *)p;
}
#else
static void *cl_symbol(const char *name) { return dlsym(g_cl_lib, name); }
#endif

static int cl_load(void)
{
#ifdef _WIN32
    g_cl_lib = LoadLibraryA("OpenCL.dll");
#else
    g_cl_lib = dlopen("libOpenCL.so.1", RTLD_NOW);
    if (!g_cl_lib) g_cl_lib = dlopen("libOpenCL.so", RTLD_NOW);
#endif
    if (!g_cl_lib) return 0;
#define LOAD_CL(fn) do { \
        p_##fn = (void *)cl_symbol(#fn); \
        if (!p_##fn) return 0; \
    } while (0)
    LOAD_CL(clGetPlatformIDs);
    LOAD_CL(clGetPlatformInfo);
    LOAD_CL(clGetDeviceIDs);
    LOAD_CL(clGetDeviceInfo);
    LOAD_CL(clCreateContext);
    LOAD_CL(clCreateCommandQueue);
    LOAD_CL(clCreateProgramWithSource);
    LOAD_CL(clBuildProgram);
    LOAD_CL(clGetProgramBuildInfo);
    LOAD_CL(clCreateKernel);
    LOAD_CL(clSetKernelArg);
    LOAD_CL(clCreateBuffer);
    LOAD_CL(clEnqueueWriteBuffer);
    LOAD_CL(clEnqueueReadBuffer);
    LOAD_CL(clEnqueueNDRangeKernel);
    LOAD_CL(clFinish);
    LOAD_CL(clReleaseMemObject);
    LOAD_CL(clReleaseKernel);
    LOAD_CL(clReleaseProgram);
    LOAD_CL(clReleaseCommandQueue);
    LOAD_CL(clReleaseContext);
#undef LOAD_CL
    return 1;
}

static void cl_unload(void)
{
#ifdef _WIN32
    if (g_cl_lib) { FreeLibrary(g_cl_lib); g_cl_lib = NULL; }
#else
    if (g_cl_lib) { dlclose(g_cl_lib); g_cl_lib = NULL; }
#endif
}

/* ------------------------------- OpenCL kernel ---------------------------- */
static const char *CL_KERNEL_SRC =
"typedef unsigned char uchar;\n"
"typedef unsigned int uint;\n"
"typedef unsigned long ulong;\n"
"#pragma OPENCL EXTENSION cl_khr_int64_base_atomics : enable\n"
"\n"
"#define P1 65521u\n"
"#define P2 65519u\n"
"#define P3 65497u\n"
"#define P4 65479u\n"
"\n"
"/* status: 0 = mismatch, 1 = match, 2 = denominator 0 mod p (prime unusable)\n"
"   cv[tok] packs the four 16-bit residues of a chunk. */\n"
"#define MAKE_EVAL(NAME, P, SHIFT) \\\n"
"static uint NAME(__global const ulong *cv, uint m, __global const uchar *toks, uint ops, int target) { \\\n"
"    uint num[10], den[10]; \\\n"
"    uint sp = 0, o = ops; \\\n"
"    int tg = target % (int)(P); \\\n"
"    uint tmod = (uint)(tg < 0 ? tg + (int)(P) : tg); \\\n"
"    for (uint t = 0; t < 2u * m - 1u; ++t) { \\\n"
"        uint tok = (uint)toks[t]; \\\n"
"        if (tok < 16u) { \\\n"
"            uint d = (uint)((cv[tok] >> (SHIFT)) & 65535ul); \\\n"
"            num[sp] = d; den[sp] = 1u; ++sp; \\\n"
"        } else { \\\n"
"            uint b = --sp; uint a = b - 1u; \\\n"
"            uint op = o & 3u; o >>= 2; \\\n"
"            uint na = num[a], da = den[a], nb = num[b], db = den[b]; \\\n"
"            uint rn, rd; \\\n"
"            if (op == 0u) { \\\n"
"                uint x = (uint)((ulong)na * db % (P)); \\\n"
"                uint y = (uint)((ulong)nb * da % (P)); \\\n"
"                rn = x + y; if (rn >= (P)) rn -= (P); \\\n"
"                rd = (uint)((ulong)da * db % (P)); \\\n"
"            } else if (op == 1u) { \\\n"
"                uint x = (uint)((ulong)na * db % (P)); \\\n"
"                uint y = (uint)((ulong)nb * da % (P)); \\\n"
"                rn = (x >= y) ? (x - y) : (x + (P) - y); \\\n"
"                rd = (uint)((ulong)da * db % (P)); \\\n"
"            } else if (op == 2u) { \\\n"
"                rn = (uint)((ulong)na * nb % (P)); \\\n"
"                rd = (uint)((ulong)da * db % (P)); \\\n"
"            } else { \\\n"
"                if (nb == 0u) return 2u; \\\n"
"                rn = (uint)((ulong)na * db % (P)); \\\n"
"                rd = (uint)((ulong)da * nb % (P)); \\\n"
"            } \\\n"
"            if (rd == 0u) return 2u; \\\n"
"            num[a] = rn; den[a] = rd; \\\n"
"        } \\\n"
"    } \\\n"
"    if (sp != 1u) return 0u; \\\n"
"    { uint want = (uint)((ulong)tmod * den[0] % (P)); \\\n"
"      return (num[0] == want) ? 1u : 0u; } \\\n"
"}\n"
"\n"
"MAKE_EVAL(eval_p1, P1, 0)\n"
"MAKE_EVAL(eval_p2, P2, 16)\n"
"MAKE_EVAL(eval_p3, P3, 32)\n"
"MAKE_EVAL(eval_p4, P4, 48)\n"
"\n"
"static int eval_all(__global const ulong *cv, uint m, __global const uchar *toks, uint ops, int target) {\n"
"    uint s; int any = 0;\n"
"    s = eval_p1(cv, m, toks, ops, target); if (s == 0u) return 0; if (s == 1u) any = 1;\n"
"    s = eval_p2(cv, m, toks, ops, target); if (s == 0u) return 0; if (s == 1u) any = 1;\n"
"    s = eval_p3(cv, m, toks, ops, target); if (s == 0u) return 0; if (s == 1u) any = 1;\n"
"    s = eval_p4(cv, m, toks, ops, target); if (s == 0u) return 0; if (s == 1u) any = 1;\n"
"    return any;\n"
"}\n"
"\n"
"/* Minimal parenthesis pairs when printed with normal precedence and\n"
"   left-associativity. prec: atom=3, additive=1, multiplicative=2. */\n"
"static uint paren_pairs(__global const uchar *toks, uint m, uint ops) {\n"
"    uint prec[10];\n"
"    uint sp = 0, pairs = 0, o = ops;\n"
"    for (uint t = 0; t < 2u * m - 1u; ++t) {\n"
"        uint tok = (uint)toks[t];\n"
"        if (tok < 16u) {\n"
"            prec[sp++] = 3u;\n"
"        } else {\n"
"            uint op = o & 3u; o >>= 2;\n"
"            uint rp = prec[--sp];\n"
"            uint lp = prec[--sp];\n"
"            uint pp = (op < 2u) ? 1u : 2u;\n"
"            if (lp < pp) pairs++;\n"
"            if (rp < pp || (rp == pp && (op == 1u || op == 3u))) pairs++;\n"
"            prec[sp++] = pp;\n"
"        }\n"
"    }\n"
"    return pairs;\n"
"}\n"
"\n"
"/* 2-D launch: dim 0 = expression index inside a partition, dim 1 = partition.\n"
"   result layout:\n"
"     optimize == 0 (first hit):  [0]=1, [1]=m, [2]=row, [3]=ex\n"
"     optimize == 1 (best score): first 8 bytes are one ulong://n"
"        bits 48..63 = parens*32 + operators, 40..43 = m,\n"
"        31..39 = row, 0..30 = expression index */\n"
"__kernel void solve67_scan(__global const ulong *chunk_mods,\n"
"                           uint m,\n"
"                           __global const uchar *trees,\n"
"                           uint tree_off,\n"
"                           uint expr_count,\n"
"                           uint expr_base,\n"
"                           uint part_row_base,\n"
"                           uint part_count,\n"
"                           uint op_shift,\n"
"                           uint require_all,\n"
"                           __global uint *result,\n"
"                           int target,\n"
"                           uint optimize) {\n"
"    uint gx = (uint)get_global_id(0);\n"
"    uint gy = (uint)get_global_id(1);\n"
"    if (gy >= part_count) return;\n"
"    if (optimize == 0u && result[0] != 0xFFFFFFFFu) return;\n"
"    uint ex = expr_base + gx;\n"
"    if (ex >= expr_count) return;\n"
"    uint ops = ex & ((1u << op_shift) - 1u);\n"
"    uint tree_local = ex >> op_shift;\n"
"    if (require_all) {\n"
"        uint x = ops, mk = 0;\n"
"        for (uint i = 0; i < m - 1u; ++i) { mk |= 1u << (x & 3u); x >>= 2; }\n"
"        if (mk != 15u) return;\n"
"    }\n"
"    uint row = part_row_base + gy;\n"
"    __global const ulong *cv = chunk_mods + (ulong)row * 10ul;\n"
"    __global const uchar *toks = trees + (ulong)(tree_off + tree_local) * 19ul;\n"
"    if (eval_all(cv, m, toks, ops, target)) {\n"
"        if (optimize == 0u) {\n"
"            if (atomic_cmpxchg(result, 0xFFFFFFFFu, 1u) == 0xFFFFFFFFu) {\n"
"                result[1] = m;\n"
"                result[2] = row;\n"
"                result[3] = ex;\n"
"            }\n"
"        } else {\n"
"            uint pc = paren_pairs(toks, m, ops);\n"
"            uint score = (pc << 5) | (m - 1u);\n"
"            ulong packed = ((ulong)score << 48) | ((ulong)m << 40) | ((ulong)row << 31) | (ulong)ex;\n"
"            __global volatile ulong *bp = (__global volatile ulong *)result;\n"
"            ulong approx = *bp;\n"
"            if (packed < approx) {\n"
"                ulong old = atom_add(bp, 0ul);\n"
"                while (packed < old) {\n"
"                    ulong prev = atom_cmpxchg(bp, old, packed);\n"
"                    if (prev == old) break;\n"
"                    old = prev;\n"
"                }\n"
"            }\n"
"        }\n"
"    }\n"
"}\n";

/* A dedicated kernel for no-parenthesis expressions.  Each work item is one
   split mask plus one operator sequence; the four-prime filter matches the
   CPU flat search so a hit only needs exact rational verification on the CPU. */
static const char *CL_FLAT_SRC =
"typedef unsigned char uchar;\n"
"typedef unsigned int uint;\n"
"typedef unsigned long ulong;\n"
"#define FP1 65521u\n"
"#define FP2 65519u\n"
"#define FP3 65497u\n"
"#define FP4 65479u\n"
"static uint flat_eval_prime(__global const uchar *d, uint n, uint mask,\n"
"                            uint code, int target, uint P) {\n"
"    uint a=0u,b=1u,p=0u,q=1u,x=(uint)d[0],op=0u;\n"
"    int tg = target % (int)P;\n"
"    uint tmod = (uint)(tg < 0 ? tg + (int)P : tg);\n"
"    for (uint i=1u; i<=n; ++i) {\n"
"        if (i < n && !(mask & (1u << (i-1u)))) {\n"
"            x = (uint)(((ulong)x*10ul + (ulong)d[i]) % (ulong)P);\n"
"            continue;\n"
"        }\n"
"        x = x % P;\n"
"        if (op < 2u) {\n"
"            a = (uint)(((ulong)a*q + (ulong)p*b) % (ulong)P);\n"
"            b = (uint)(((ulong)b*q) % (ulong)P);\n"
"            p = op ? (x ? P - x : 0u) : x;\n"
"            q = 1u;\n"
"        } else if (op == 2u) {\n"
"            p = (uint)(((ulong)p*x) % (ulong)P);\n"
"        } else {\n"
"            if (x == 0u) return 2u;\n"
"            q = (uint)(((ulong)q*x) % (ulong)P);\n"
"        }\n"
"        if (b == 0u || q == 0u) return 2u;\n"
"        if (i == n) break;\n"
"        x = (uint)d[i];\n"
"        op = code & 3u;\n"
"        code >>= 2;\n"
"    }\n"
"    if (b == 0u || q == 0u) return 2u;\n"
"    uint lhs = (uint)(((ulong)a*q + (ulong)p*b) % (ulong)P);\n"
"    uint den = (uint)(((ulong)b*q) % (ulong)P);\n"
"    if (den == 0u) return 2u;\n"
"    uint rhs = (uint)(((ulong)tmod*den) % (ulong)P);\n"
"    return lhs == rhs ? 1u : 0u;\n"
"}\n"
"__kernel void solve67_flat(__global const uchar *d,\n"
"                           __global const uint *masks,\n"
"                           uint n, uint k, uint shift, uint require_all,\n"
"                           int target, uint base,\n"
"                           __global uint *count, __global uint *hits) {\n"
"    uint ix = base + (uint)get_global_id(0);\n"
"    uint mask = masks[ix >> shift];\n"
"    uint code = ix;\n"
"    if (require_all) {\n"
"        uint x = code, mk = 0u;\n"
"        for (uint i = 0u; i < k; ++i) { mk |= 1u << (x & 3u); x >>= 2; }\n"
"        if (mk != 15u) return;\n"
"    }\n"
"    uint any = 0u, s;\n"
"    s = flat_eval_prime(d, n, mask, code, target, FP1);\n"
"    if (s == 0u) return; if (s == 1u) any = 1u;\n"
"    s = flat_eval_prime(d, n, mask, code, target, FP2);\n"
"    if (s == 0u) return; if (s == 1u) any = 1u;\n"
"    s = flat_eval_prime(d, n, mask, code, target, FP3);\n"
"    if (s == 0u) return; if (s == 1u) any = 1u;\n"
"    s = flat_eval_prime(d, n, mask, code, target, FP4);\n"
"    if (s == 0u) return; if (s == 1u) any = 1u;\n"
"    if (any) {\n"
"        uint pos = atomic_inc(count);\n"
"        if (pos < 65536u) hits[pos] = ix;\n"
"    }\n"
"}\n";

/* OpenCL helpers */
static int cl_get_str(cl_device_id dev, cl_uint what, char *buf, size_t bufsz)
{
    size_t got = 0;
    cl_int err = p_clGetDeviceInfo(dev, what, bufsz, buf, &got);
    if (err != CL_SUCCESS) { buf[0] = 0; return 0; }
    buf[bufsz - 1] = 0;
    return 1;
}

static int cl_get_u64(cl_device_id dev, cl_uint what, cl_ulong *out)
{
    cl_ulong v = 0; size_t got = 0;
    cl_int err = p_clGetDeviceInfo(dev, what, sizeof(v), &v, &got);
    if (err != CL_SUCCESS) return 0;
    *out = v; return 1;
}

typedef struct {
    cl_platform_id platform;
    cl_device_id device;
    char name[256];
    cl_ulong cus;
    cl_ulong gmem;
} GpuDev;

static int find_gpu_devices(GpuDev *devs, int maxdevs)
{
    cl_uint np = 0;
    if (p_clGetPlatformIDs(0, NULL, &np) != CL_SUCCESS || np == 0) return 0;
    cl_platform_id plats[16];
    if (np > 16) np = 16;
    if (p_clGetPlatformIDs(np, plats, NULL) != CL_SUCCESS) return 0;
    int ndev = 0;
    for (cl_uint pi = 0; pi < np; pi++) {
        cl_uint nd = 0;
        if (p_clGetDeviceIDs(plats[pi], CL_DEVICE_TYPE_GPU, 0, NULL, &nd) != CL_SUCCESS) continue;
        cl_device_id ids[16];
        if (nd > 16) nd = 16;
        if (p_clGetDeviceIDs(plats[pi], CL_DEVICE_TYPE_GPU, nd, ids, NULL) != CL_SUCCESS) continue;
        for (cl_uint di = 0; di < nd && ndev < maxdevs; di++) {
            cl_ulong avail = 0;
            if (cl_get_u64(ids[di], CL_DEVICE_AVAILABLE, &avail) && avail == 0) continue;
            cl_ulong cus = 0;
            if (!cl_get_u64(ids[di], CL_DEVICE_MAX_COMPUTE_UNITS, &cus)) cus = 0;
            if (cus < GPU_MIN_COMPUTE_UNITS) continue;
            GpuDev *g = &devs[ndev];
            g->platform = plats[pi];
            g->device = ids[di];
            cl_get_str(ids[di], CL_DEVICE_NAME, g->name, sizeof(g->name));
            g->cus = cus;
            if (!cl_get_u64(ids[di], CL_DEVICE_GLOBAL_MEM_SIZE, &g->gmem)) g->gmem = 0;
            ndev++;
        }
    }
    return ndev;
}

#define GPU_CHUNK_TARGET_ITEMS 1048576u
#define GPU_DEFAULT_MAX 134217728ULL
static const uint32_t CL_PRIMES[4] = { 65521u, 65519u, 65497u, 65479u };

typedef struct {
    cl_context ctx;
    cl_command_queue queue;
    cl_program prog;
    cl_kernel kern;
    cl_mem trees_buf;
    cl_mem chunk_buf;
    cl_mem result_buf;
    GpuDev dev;
    unsigned char (*trees)[MAXTOK];
    uint16_t *part_masks;
    uint32_t total_rows;
    uint32_t part_row_off[MAXN + 1];
    uint32_t part_cnt[MAXN + 1];
    uint32_t tree_off[MAXN + 1];
    uint32_t tree_cnt[MAXN + 1];
    uint32_t expr_per_part[MAXN + 1];
    uint32_t block_expr[MAXN + 1];
    uint32_t expr_chunk[MAXN + 1];
    uint64_t total_work;
    int n;
} GpuCtx;

static int gpu_init(GpuCtx *g, const GpuDev *dev, int n, int device_index)
{
    (void)device_index;
    memset(g, 0, sizeof(*g));
    g->dev = *dev;
    g->n = n;

    /* Partition masks, grouped by number of chunks m (popcount(mask)+1). */
    g->total_rows = 1u << (n - 1);
    g->part_masks = (uint16_t *)malloc((size_t)g->total_rows * sizeof(uint16_t));
    if (!g->part_masks) { fprintf(stderr, "out of memory (partitions)\n"); return 0; }
    uint32_t row = 0;
    for (int m = 1; m <= n; m++) {
        g->part_row_off[m] = row;
        uint32_t cnt = 0;
        for (uint32_t mask = 0; mask < g->total_rows; mask++) {
            if (__builtin_popcount(mask) == (unsigned)(m - 1)) {
                g->part_masks[row++] = (uint16_t)mask;
                cnt++;
            }
        }
        g->part_cnt[m] = cnt;
    }

    /* Tree tables for every chunk count 1..n, concatenated into g->trees. */
    uint32_t total_trees = 0;
    for (int m = 1; m <= n; m++) {
        unsigned char (*tmp)[MAXTOK] = NULL;
        int cnt = build_all_trees(m, &tmp);
        g->tree_off[m] = total_trees;
        g->tree_cnt[m] = (uint32_t)cnt;
        unsigned char (*nt)[MAXTOK] = (unsigned char (*)[MAXTOK])realloc(
            g->trees, (size_t)(total_trees + (uint32_t)cnt) * MAXTOK);
        if (!nt) { free(tmp); fprintf(stderr, "out of memory (trees)\n"); free(g->part_masks); g->part_masks = NULL; return 0; }
        g->trees = nt;
        memcpy(g->trees + total_trees, tmp, (size_t)cnt * MAXTOK);
        total_trees += (uint32_t)cnt;
        free(tmp);
    }

    g->total_work = 0;
    for (int m = 1; m <= n; m++) {
        uint32_t op_shift = (uint32_t)(2 * (m - 1));
        uint32_t perm = 1u << op_shift;
        uint64_t ep = (uint64_t)g->tree_cnt[m] * (uint64_t)perm;
        uint64_t be = ep * (uint64_t)g->part_cnt[m];
        if (ep > 0xFFFFFFFFULL || be > 0xFFFFFFFEULL) {
            fprintf(stderr, "GPU work block too large for 32-bit index (m=%d)\n", m);
            free(g->trees); g->trees = NULL;
            free(g->part_masks); g->part_masks = NULL;
            return 0;
        }
        g->expr_per_part[m] = (uint32_t)ep;
        g->block_expr[m] = (uint32_t)be;
        uint32_t c = GPU_CHUNK_TARGET_ITEMS / g->part_cnt[m];
        c = (c / 256u) * 256u;
        if (c < 256u) c = 256u;
        if (c > (uint32_t)ep) c = (uint32_t)ep;
        g->expr_chunk[m] = c;
        g->total_work += be;
    }

    cl_int err = 0;
    cl_device_id devid = dev->device;
    g->ctx = p_clCreateContext(NULL, 1, &devid, NULL, NULL, &err);
    if (!g->ctx || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: clCreateContext failed (%d)\n", err); goto fail; }
    g->queue = p_clCreateCommandQueue(g->ctx, devid, 0, &err);
    if (!g->queue || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: clCreateCommandQueue failed (%d)\n", err); goto fail; }

    const char *src = CL_KERNEL_SRC;
    size_t srclen = strlen(src);
    g->prog = p_clCreateProgramWithSource(g->ctx, 1, &src, &srclen, &err);
    if (!g->prog || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: clCreateProgramWithSource failed (%d)\n", err); goto fail; }
    err = p_clBuildProgram(g->prog, 1, &devid, "-cl-fast-relaxed-math", NULL, NULL);
    if (err != CL_SUCCESS) {
        char log[8192]; size_t got = 0;
        log[0] = 0;
        p_clGetProgramBuildInfo(g->prog, devid, CL_PROGRAM_BUILD_LOG, sizeof(log), log, &got);
        fprintf(stderr, "OpenCL build failed (%d):\n%s\n", err, log);
        goto fail;
    }
    g->kern = p_clCreateKernel(g->prog, "solve67_scan", &err);
    if (!g->kern || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: clCreateKernel failed (%d)\n", err); goto fail; }

    size_t tree_bytes = (size_t)total_trees * MAXTOK;
    g->trees_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR,
                                    tree_bytes, (void *)g->trees, &err);
    if (!g->trees_buf || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: tree buffer failed (%d)\n", err); goto fail; }
    size_t chunk_bytes = (size_t)g->total_rows * 10u * sizeof(cl_ulong);
    g->chunk_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_ONLY, chunk_bytes, NULL, &err);
    if (!g->chunk_buf || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: chunk buffer failed (%d)\n", err); goto fail; }
    uint32_t init_res[8] = { 0xFFFFFFFFu, 0, 0, 0, 0, 0, 0, 0 };
    g->result_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR,
                                     sizeof(init_res), init_res, &err);
    if (!g->result_buf || err != CL_SUCCESS) { fprintf(stderr, "OpenCL: result buffer failed (%d)\n", err); goto fail; }
    return 1;

fail:
    if (g->trees_buf) p_clReleaseMemObject(g->trees_buf);
    if (g->chunk_buf) p_clReleaseMemObject(g->chunk_buf);
    if (g->result_buf) p_clReleaseMemObject(g->result_buf);
    if (g->kern) p_clReleaseKernel(g->kern);
    if (g->prog) p_clReleaseProgram(g->prog);
    if (g->queue) p_clReleaseCommandQueue(g->queue);
    if (g->ctx) p_clReleaseContext(g->ctx);
    free(g->trees); g->trees = NULL;
    free(g->part_masks); g->part_masks = NULL;
    memset(g, 0, sizeof(*g));
    return 0;
}

static void gpu_free(GpuCtx *g)
{
    if (g->trees_buf) p_clReleaseMemObject(g->trees_buf);
    if (g->chunk_buf) p_clReleaseMemObject(g->chunk_buf);
    if (g->result_buf) p_clReleaseMemObject(g->result_buf);
    if (g->kern) p_clReleaseKernel(g->kern);
    if (g->prog) p_clReleaseProgram(g->prog);
    if (g->queue) p_clReleaseCommandQueue(g->queue);
    if (g->ctx) p_clReleaseContext(g->ctx);
    free(g->trees);
    free(g->part_masks);
    memset(g, 0, sizeof(*g));
}

/* Build the per-partition packed chunk residues for a concrete digit string. */
static void build_chunk_mods(const GpuCtx *g, const int *dig, uint64_t *out)
{
    int n = g->n;
    for (uint32_t row = 0; row < g->total_rows; row++) {
        uint16_t mask = g->part_masks[row];
        uint64_t cur = 0;
        int ci = 0;
        for (int d = 0; d < n; d++) {
            cur = cur * 10u + (uint64_t)dig[d];
            if (d == n - 1 || ((mask >> d) & 1u)) {
                uint64_t packed = 0;
                for (int p = 0; p < 4; p++) {
                    uint64_t r = cur % (uint64_t)CL_PRIMES[p];
                    packed |= (r & 0xFFFFu) << (16 * p);
                }
                out[(size_t)row * 10u + (size_t)ci] = packed;
                ci++;
                cur = 0;
            }
        }
        /* unused leaf slots stay 0 */
    }
}

/* Launch one 2-D job. Returns 1 on a modular hit in result[1..3]. */
static int gpu_launch_job(GpuCtx *g, int64_t target, int require_all,
                          uint32_t m, uint32_t expr_base, uint32_t expr_count_job,
                          int optimize, uint32_t res[8])
{
    uint32_t init_res[8];
    memset(init_res, 0, sizeof(init_res));
    if (optimize) {
        init_res[0] = 0xFFFFFFFFu;
        init_res[1] = 0xFFFFFFFFu; /* ulong best = all ones */
    } else {
        init_res[0] = 0xFFFFFFFFu; /* first-hit sentinel */
    }
    cl_int err = p_clEnqueueWriteBuffer(g->queue, g->result_buf, CL_TRUE, 0,
                                        sizeof(init_res), init_res, 0, NULL, NULL);
    if (err != CL_SUCCESS) { fprintf(stderr, "OpenCL write result failed (%d)\n", err); return 0; }

    uint32_t arg_m = m;
    uint32_t arg_tree_off = g->tree_off[m];
    uint32_t arg_expr_count = g->expr_per_part[m];
    uint32_t arg_expr_base = expr_base;
    uint32_t arg_row_base = g->part_row_off[m];
    uint32_t arg_part_count = g->part_cnt[m];
    uint32_t arg_op_shift = (uint32_t)(2 * (m - 1));
    uint32_t arg_require = require_all ? 1u : 0u;
    int32_t arg_target = (int32_t)target;
    uint32_t arg_optimize = optimize ? 1u : 0u;

    err = p_clSetKernelArg(g->kern, 0, sizeof(cl_mem), &g->chunk_buf);
    err |= p_clSetKernelArg(g->kern, 1, sizeof(arg_m), &arg_m);
    err |= p_clSetKernelArg(g->kern, 2, sizeof(cl_mem), &g->trees_buf);
    err |= p_clSetKernelArg(g->kern, 3, sizeof(arg_tree_off), &arg_tree_off);
    err |= p_clSetKernelArg(g->kern, 4, sizeof(arg_expr_count), &arg_expr_count);
    err |= p_clSetKernelArg(g->kern, 5, sizeof(arg_expr_base), &arg_expr_base);
    err |= p_clSetKernelArg(g->kern, 6, sizeof(arg_row_base), &arg_row_base);
    err |= p_clSetKernelArg(g->kern, 7, sizeof(arg_part_count), &arg_part_count);
    err |= p_clSetKernelArg(g->kern, 8, sizeof(arg_op_shift), &arg_op_shift);
    err |= p_clSetKernelArg(g->kern, 9, sizeof(arg_require), &arg_require);
    err |= p_clSetKernelArg(g->kern, 10, sizeof(cl_mem), &g->result_buf);
    err |= p_clSetKernelArg(g->kern, 11, sizeof(arg_target), &arg_target);
    err |= p_clSetKernelArg(g->kern, 12, sizeof(arg_optimize), &arg_optimize);
    if (err != CL_SUCCESS) { fprintf(stderr, "OpenCL set args failed (%d)\n", err); return 0; }

    uint32_t local = 256;
    uint32_t g0 = ((expr_count_job + local - 1) / local) * local;
    size_t gsz[2] = { (size_t)g0, (size_t)arg_part_count };
    size_t lsz[2] = { (size_t)local, 1 };
    err = p_clEnqueueNDRangeKernel(g->queue, g->kern, 2, NULL, gsz, lsz, 0, NULL, NULL);
    if (err != CL_SUCCESS) { fprintf(stderr, "OpenCL kernel launch failed (%d)\n", err); return 0; }
    err = p_clFinish(g->queue);
    if (err != CL_SUCCESS) { fprintf(stderr, "OpenCL finish failed (%d)\n", err); return 0; }
    err = p_clEnqueueReadBuffer(g->queue, g->result_buf, CL_TRUE, 0, sizeof(init_res), res, 0, NULL, NULL);
    if (err != CL_SUCCESS) { fprintf(stderr, "OpenCL read result failed (%d)\n", err); return 0; }
    if (optimize) {
        uint64_t packed = ((uint64_t)res[1] << 32) | (uint64_t)res[0];
        return (packed != UINT64_MAX) ? 1 : 0;
    }
    return (res[0] != 0xFFFFFFFFu) ? 1 : 0;
}

/* ------------------------------------------------------------------------- */
/* problem scanning / solving                                                 */
/* ------------------------------------------------------------------------- */
typedef struct {
    int digits[MAXN];
    int n;
    char label[128];
} Problem;

static int parse_digits(const char *s, Problem *p)
{
    int n = 0;
    for (const char *q = s; *q; q++) {
        if (isspace((unsigned char)*q) || *q == '_' || *q == ',' || *q == '-') continue;
        if (!isdigit((unsigned char)*q)) return 0;
        if (n >= MAXN) return 0;
        p->digits[n++] = *q - '0';
    }
    if (n < 1) return 0;
    p->n = n;
    snprintf(p->label, sizeof(p->label), "%s", s);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Fast zero-parenthesis search: split digits into numbers, then enumerate    */
/* operator symbols by increasing operator count.  Because no expression can   */
/* use fewer than zero parenthesis pairs, the first layer that yields a       */
/* solution already proves both criteria minimal: 0 pairs, fewest operators.  */
/* ------------------------------------------------------------------------- */
#define FLAT_MODP 2305843009213693951ULL

static inline uint64_t flat_addm(uint64_t a, uint64_t b)
{
    uint64_t r = a + b;
    if (r >= FLAT_MODP) r -= FLAT_MODP;
    return r;
}

static inline uint64_t flat_subm(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : a + FLAT_MODP - b;
}

static inline uint64_t flat_mulm(uint64_t a, uint64_t b)
{
    __uint128_t p = (__uint128_t)a * b;
    uint64_t lo = (uint64_t)p & FLAT_MODP;
    uint64_t hi = (uint64_t)(p >> 61);
    uint64_t r = lo + hi;
    r = (r & FLAT_MODP) + (r >> 61);
    if (r >= FLAT_MODP) r -= FLAT_MODP;
    return r;
}

static uint64_t flat_invm(uint64_t a)
{
    uint64_t e = FLAT_MODP - 2u, r = 1u;
    while (e) {
        if (e & 1u) r = flat_mulm(r, a);
        a = flat_mulm(a, a);
        e >>= 1;
    }
    return r;
}

typedef struct {
    int n, k, track, concat;
    const int *dig;
    Frac tgt;
    uint64_t target_mod;
    int64_t cv[MAXN][MAXN];
    uint64_t cm[MAXN][MAXN];
    uint64_t ci[MAXN][MAXN];
    uint16_t parts[2048];
    int nparts;
    char *out;
    size_t outsz;
#ifdef _WIN32
    volatile LONG found;
#else
    volatile int found;
#endif
} FlatCtx;

static int flat_try_win(FlatCtx *c, const char *s)
{
#ifdef _WIN32
    if (InterlockedCompareExchange(&c->found, 1, 0) != 0) return 0;
#else
    if (c->found) return 0;
    c->found = 1;
#endif
    snprintf(c->out, c->outsz, "%s", s);
    return 1;
}

static int flat_exact_ok(const int64_t *cv, int k, uint32_t code, const Frac *tgt)
{
    Frac sumv = frac_from_int(0), termv = frac_from_int(cv[0]), r;
    int pend = 0;
    uint32_t x = code;
    for (int i = 0; i < k; i++) {
        int op = (int)(x & 3u); x >>= 2;
        if (op < 2) {
            int ok = pend ? frac_sub(sumv, termv, &r) : frac_add(sumv, termv, &r);
            if (!ok) return 0;
            sumv = r; pend = op; termv = frac_from_int(cv[i + 1]);
        } else if (op == 2) {
            if (!frac_mul(termv, frac_from_int(cv[i + 1]), &r)) return 0;
            termv = r;
        } else {
            if (cv[i + 1] == 0) return 0;
            if (!frac_div(termv, frac_from_int(cv[i + 1]), &r)) return 0;
            termv = r;
        }
    }
    if (!(pend ? frac_sub(sumv, termv, &r) : frac_add(sumv, termv, &r))) return 0;
    return frac_eq(r, *tgt);
}

static void flat_scan_range(FlatCtx *c, uint64_t start, uint64_t end)
{
    const int n = c->n, k = c->k;
    const int sh = 2 * k;
    const uint64_t codes = 1ULL << sh;
    const uint64_t codeMask = codes - 1u;
    uint64_t idx = start;
    uint32_t pi = (uint32_t)(idx >> sh);
    uint32_t code = (uint32_t)(idx & codeMask);

    while (idx < end && !c->found) {
        if (pi >= (uint32_t)c->nparts) return;
        uint16_t pm = c->parts[pi];
        int64_t cval[MAXN];
        uint64_t cmv[MAXN], civ[MAXN];
        int ci = 0, s = 0;
        for (int g = 0; g < n; g++) {
            if (g == n - 1 || ((pm >> g) & 1u)) {
                cval[ci] = c->cv[s][g];
                cmv[ci] = c->cm[s][g];
                civ[ci] = c->ci[s][g];
                ci++;
                s = g + 1;
            }
        }
        uint64_t partRemain = codes - code;
        uint64_t rangeRemain = end - idx;
        uint64_t take = partRemain < rangeRemain ? partRemain : rangeRemain;
        uint32_t codeEnd = code + (uint32_t)take;

        for (; code < codeEnd; code++, idx++) {
            if (c->found) return;
            uint64_t sum = 0, term = cmv[0];
            int pend = 0, bad = 0;
            uint32_t x = code, used = 0;
            for (int i = 0; i < k; i++) {
                int op = (int)(x & 3u); x >>= 2;
                if (c->track) used |= 1u << op;
                if (op < 2) {
                    sum = pend ? flat_subm(sum, term) : flat_addm(sum, term);
                    pend = op;
                    term = cmv[i + 1];
                } else if (op == 2) {
                    term = flat_mulm(term, cmv[i + 1]);
                } else {
                    if (cmv[i + 1] == 0) { bad = 1; break; }
                    term = flat_mulm(term, civ[i + 1]);
                }
            }
            if (bad) continue;
            sum = pend ? flat_subm(sum, term) : flat_addm(sum, term);
            if (sum != c->target_mod) continue;
            if (c->track && used != 15u) continue;
            if (!flat_exact_ok(cval, k, code, &c->tgt)) continue;

            char buf[64];
            int p = 0;
            uint32_t y = code;
            for (int g = 0; g < n; g++) {
                buf[p++] = (char)('0' + c->dig[g]);
                if (g < n - 1 && ((pm >> g) & 1u)) {
                    int op = (int)(y & 3u); y >>= 2;
                    buf[p++] = "+-*/"[op];
                }
            }
            buf[p] = 0;
            if ((size_t)p >= c->outsz) continue;
            if (flat_try_win(c, buf)) return;
        }
        pi++;
        code = 0;
    }
}

#ifdef _WIN32
typedef struct {
    FlatCtx *ctx;
    uint64_t start, end;
} FlatThreadArg;

static DWORD WINAPI flat_thread_proc(LPVOID param)
{
    FlatThreadArg *a = (FlatThreadArg *)param;
    flat_scan_range(a->ctx, a->start, a->end);
    return 0;
}
#endif

static void flat_run_layer(FlatCtx *c, uint64_t total)
{
    if (total == 0) return;
#ifdef _WIN32
    int nt = cpu_worker_count();
    if (nt > 1 && total >= 65536) {
        HANDLE handles[MAX_CPU_THREADS];
        FlatThreadArg args[MAX_CPU_THREADS];
        int made = 0;
        for (int i = 0; i < nt; i++) {
            args[i].ctx = c;
            args[i].start = total * (uint64_t)i / (uint64_t)nt;
            args[i].end = total * (uint64_t)(i + 1) / (uint64_t)nt;
            if (args[i].start == args[i].end) continue;
            HANDLE h = CreateThread(NULL, 0, flat_thread_proc, &args[i], 0, NULL);
            if (h) handles[made++] = h;
            else flat_scan_range(c, args[i].start, args[i].end);
        }
        if (made > 0) WaitForMultipleObjects((DWORD)made, handles, TRUE, INFINITE);
        for (int i = 0; i < made; i++) CloseHandle(handles[i]);
        return;
    }
#endif
    flat_scan_range(c, 0, total);
}

static int solve_cpu_flat_range(const Problem *p, int64_t target, int track, int concat,
                                int k_lo, int k_hi, char *expr, size_t exprsz,
                                int verbose, double *time_out)
{
    double t0 = now_sec();
    FlatCtx c;
    memset(&c, 0, sizeof(c));
    c.n = p->n;
    c.dig = p->digits;
    c.track = track;
    c.concat = concat;
    c.tgt = frac_from_int(target);
    int64_t tm = target % (int64_t)FLAT_MODP;
    if (tm < 0) tm += (int64_t)FLAT_MODP;
    c.target_mod = (uint64_t)tm;
    c.out = expr;
    c.outsz = exprsz;

    for (int i = 0; i < p->n; i++) {
        int64_t v = 0;
        for (int j = i; j < p->n; j++) {
            v = v * 10 + p->digits[j];
            c.cv[i][j] = v;
            c.cm[i][j] = (uint64_t)v % FLAT_MODP;
            c.ci[i][j] = c.cm[i][j] ? flat_invm(c.cm[i][j]) : 0;
        }
    }

    int ngaps = p->n - 1;
    if (k_lo < 0) k_lo = 0;
    if (k_hi > ngaps) k_hi = ngaps;
    uint32_t allparts = 1u << ngaps;
    for (int k = k_lo; k <= k_hi; k++) {
        if (!concat && k != ngaps) continue;
        if (track && k < 4) continue;
        int np = 0;
        for (uint32_t mask = 0; mask < allparts; mask++) {
            if (__builtin_popcount(mask) == (unsigned)k) c.parts[np++] = (uint16_t)mask;
        }
        if (np == 0) continue;
        c.nparts = np;
        c.k = k;
        uint64_t codes = 1ULL << (2 * k);
        flat_run_layer(&c, (uint64_t)np * codes);
        if (c.found) {
            double dt = now_sec() - t0;
            if (time_out) *time_out = dt;
            if (verbose)
                fprintf(stderr, "[cpu-flat] found operators=%d (0 parenthesis pairs), time=%.3fs\n", k, dt);
            return 1;
        }
    }
    double dt = now_sec() - t0;
    if (time_out) *time_out = dt;
    if (verbose)
        fprintf(stderr, "[cpu-flat] no zero-parenthesis solution in operators %d..%d (%.3fs)\n",
                k_lo, k_hi, dt);
    return 0;
}

static int solve_cpu_flat(const Problem *p, int64_t target, int track, int concat,
                          char *expr, size_t exprsz, int verbose, double *time_out)
{
    return solve_cpu_flat_range(p, target, track, concat, 0, p->n - 1,
                                expr, exprsz, verbose, time_out);
}

/* Bounded value-only DP.  Returns:
     0 = pair budget exceeded (unknown)
     1 = finished and the target is unreachable (proved impossible)
     2 = finished and the target is reachable
   When the budget is exceeded callers must fall back to an exact method. */
static Map VDP_scratch[MAXN][MAXN];

static void value_dp_cleanup(int n)
{
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) map_free(&VDP_scratch[i][j]);
}

static int value_probe(const Problem *p, int64_t target, uint64_t pair_cap)
{
    int n = p->n;
    uint64_t pairs = 0;
    for (int len = 1; len <= n; len++) {
        for (int i = 0; i + len <= n; i++) {
            int j = i + len - 1;
            Map *M = &VDP_scratch[i][j];
            map_init(M, len == 1 ? 8 : 16);
            Frac lit = frac_from_int(chunk_value_int(p->digits, i, j));
            map_add(M, &lit, 1);
            if (len == 1) continue;
            for (int k = i; k < j; k++) {
                Map *A = &VDP_scratch[i][k], *B = &VDP_scratch[k + 1][j];
                for (size_t ia = 0; ia < A->cap; ia++) {
                    const Slot *sa = &A->slots[ia];
                    if (sa->den == 0) continue;
                    Frac fa = { sa->num, sa->den };
                    for (size_t ib = 0; ib < B->cap; ib++) {
                        const Slot *sb = &B->slots[ib];
                        if (sb->den == 0) continue;
                        pairs++;
                        if (pairs > pair_cap) {
                            value_dp_cleanup(n);
                            return 0;
                        }
                        Frac fb = { sb->num, sb->den }, r;
                        if (frac_add(fa, fb, &r)) map_add(M, &r, 1);
                        if (frac_sub(fa, fb, &r)) map_add(M, &r, 1);
                        if (frac_mul(fa, fb, &r)) map_add(M, &r, 1);
                        if (fb.n != 0 && frac_div(fa, fb, &r)) map_add(M, &r, 1);
                    }
                }
            }
        }
    }
    Frac tgt = frac_from_int(target);
    int found = map_find(&VDP_scratch[0][n - 1], &tgt) != NULL;
    value_dp_cleanup(n);
    return found ? 2 : 1;
}

static int solve_cpu(const Problem *p, int64_t target, int track, int concat,
                     int optimize, char *expr, size_t exprsz, int verbose,
                     double *time_out, uint64_t *combos_out)
{
    double t0 = now_sec();
    uint64_t combos = 0;
    Frac tgt = frac_from_int(target);
    int found = 0;
    char full[512];

    if (optimize) {
        int n = p->n;
        if (track == 0 && (concat || n == 1)) {
            int64_t cv = 0;
            for (int i = 0; i < n; i++) cv = cv * 10 + p->digits[i];
            if (cv == target) {
                for (int i = 0; i < n; i++) expr[i] = (char)('0' + p->digits[i]);
                expr[n] = 0;
                if (time_out) *time_out = now_sec() - t0;
                if (combos_out) *combos_out = 0;
                if (verbose)
                    fprintf(stderr, "[cpu] n=%d optimize=1 whole-number solution (0 parens, 0 operators)\n", n);
                return 1;
            }
        }
        int built = dp_build_cost(p->digits, n, track, concat, n - 1, &combos);
        if (!built) {
            if (time_out) *time_out = now_sec() - t0;
            if (combos_out) *combos_out = combos;
            for (int i = 0; i < MAXN; i++)
                for (int j = 0; j < MAXN; j++) cmap_free(&CDP[i][j]);
            if (verbose) fprintf(stderr, "[cpu] aborted by fused GPU result\n");
            return 0;
        }

        RootBest rb;
        root_find_best(n, target, track, &rb);
        if (g_cpu_abort) {
            if (time_out) *time_out = now_sec() - t0;
            if (combos_out) *combos_out = combos;
            for (int i = 0; i < MAXN; i++)
                for (int j = 0; j < MAXN; j++) cmap_free(&CDP[i][j]);
            if (verbose) fprintf(stderr, "[cpu] aborted by fused GPU result\n");
            return 0;
        }
        if (rb.valid && rb.split >= 0) {
            static const char ops[4] = { '+', '-', '*', '/' };
            char lbuf[256], rbuf[256];
            if (reconstruct_cost(0, rb.split, rb.fa, rb.maskA, rb.precA, rb.costA,
                                 lbuf, sizeof(lbuf)) &&
                reconstruct_cost(rb.split + 1, n - 1, rb.fb, rb.maskB, rb.precB, rb.costB,
                                 rbuf, sizeof(rbuf))) {
                int nw = snprintf(full, sizeof(full), "(%s%c%s)", lbuf, ops[rb.op], rbuf);
                if (nw > 0 && (size_t)nw < sizeof(full)) {
                    char minbuf[512];
                    if (minimize_paren_string(full, minbuf, sizeof(minbuf)))
                        snprintf(expr, exprsz, "%s", minbuf);
                    else
                        snprintf(expr, exprsz, "%s", full);
                    found = 1;
                }
            }
        }
        if (time_out) *time_out = now_sec() - t0;
        if (combos_out) *combos_out = combos;
        if (verbose) {
            size_t total_slots = 0, total_used = 0;
            for (int i = 0; i < n; i++)
                for (int j = 0; j < n; j++) {
                    total_slots += CDP[i][j].cap;
                    for (size_t k = 0; k < CDP[i][j].cap; k++)
                        if (CDP[i][j].slots[k].den != 0) total_used++;
                }
            fprintf(stderr, "[cpu] n=%d nodes(pair-combines)=%llu map_slots=%zu map_values=%zu dp_time=%.3fs optimize=1 root_only=1",
                    n, (unsigned long long)combos, total_slots, total_used, *time_out);
            if (found)
                fprintf(stderr, " best_parens=%u best_operators=%u",
                        (unsigned)(rb.cost >> 5), (unsigned)(rb.cost & 31u));
            fprintf(stderr, "\n");
        }
        for (int i = 0; i < MAXN; i++)
            for (int j = 0; j < MAXN; j++) cmap_free(&CDP[i][j]);
        return found;
    }

    dp_build(p->digits, p->n, track, concat, &combos);
    if (time_out) *time_out = now_sec() - t0;
    if (combos_out) *combos_out = combos;

    Slot *s = map_find(&DP[0][p->n - 1], &tgt);
    if (s) {
        if (track) {
            found = (s->masks & (uint16_t)(1u << 15)) != 0;
        } else {
            found = 1;
        }
    }
    if (found) {
        int want = track ? 15 : 0;
        if (!reconstruct(0, p->n - 1, tgt, want, full, sizeof(full))) {
            /* Should never happen. */
            found = 0;
        } else {
            char minbuf[512];
            if (minimize_paren_string(full, minbuf, sizeof(minbuf)))
                snprintf(expr, exprsz, "%s", minbuf);
            else
                snprintf(expr, exprsz, "%s", full);
        }
    }
    if (verbose) {
        size_t total_slots = 0, total_used = 0;
        for (int i = 0; i < p->n; i++)
            for (int j = i; j < p->n; j++) { total_slots += DP[i][j].cap; total_used += DP[i][j].used; }
        fprintf(stderr, "[cpu] n=%d nodes(pair-combines)=%llu map_slots=%zu map_values=%zu dp_time=%.3fs\n",
                p->n, (unsigned long long)combos, total_slots, total_used, *time_out);
    }
    for (int i = 0; i < MAXN; i++)
        for (int j = 0; j < MAXN; j++) map_free(&DP[i][j]);
    return found;
}

static int decode_candidate(const Problem *p, const GpuCtx *g,
                            uint32_t m, uint32_t row, uint32_t ex,
                            int64_t target, int require_all,
                            char *expr, size_t exprsz,
                            int *parens_out, int *ops_out)
{
    if (p->n != g->n) return 0;
    if (m < 1 || m > (uint32_t)g->n) return 0;
    if (row >= g->total_rows) return 0;
    uint16_t mask = g->part_masks[row];
    if ((uint32_t)(__builtin_popcount((unsigned)mask) + 1) != m) return 0;

    int64_t cvals[10];
    char cstrs[10][16];
    int ci = 0, len = 0;
    int64_t val = 0;
    char buf[16];
    for (int d = 0; d < p->n; d++) {
        buf[len++] = (char)('0' + p->digits[d]);
        val = val * 10 + p->digits[d];
        if (d == p->n - 1 || ((mask >> d) & 1u)) {
            buf[len] = 0;
            cvals[ci] = val;
            memcpy(cstrs[ci], buf, (size_t)len + 1u);
            ci++;
            len = 0;
            val = 0;
        }
    }
    if ((uint32_t)ci != m) return 0;

    uint32_t op_shift = (uint32_t)(2 * (m - 1));
    uint32_t perm = 1u << op_shift;
    uint32_t ops = ex & (perm - 1u);
    uint32_t tree_local = ex >> op_shift;
    if (tree_local >= g->tree_cnt[m]) return 0;
    const unsigned char *tokens = g->trees[g->tree_off[m] + tree_local];

    Frac v;
    uint32_t used;
    if (!eval_tree_chunks(cvals, (int)m, tokens, ops, target, require_all, &v, &used)) return 0;
    char tmp[512];
    if (!render_tree_chunks(cstrs, (int)m, tokens, ops, tmp, sizeof(tmp))) return 0;
    if (strlen(tmp) >= exprsz) return 0;
    strcpy(expr, tmp);
    if (parens_out) *parens_out = paren_pairs_count(tokens, (int)m, ops);
    if (ops_out) *ops_out = (int)m - 1;
    return 1;
}

/* Cached OpenCL context so a batch of problems pays kernel-build cost once. */
static GpuCtx g_gpu_cache;
static int g_gpu_cache_valid = 0;
static int g_gpu_cache_n = -1;
static int g_gpu_cache_dev = -1;

static void gpu_shutdown(void)
{
    if (g_gpu_cache_valid) {
        gpu_free(&g_gpu_cache);
        g_gpu_cache_valid = 0;
        g_gpu_cache_n = -1;
        g_gpu_cache_dev = -1;
    }
}

/* optimize == 0: stop at the first solution (bounded by gpu_max work items).
   optimize == 1: scan all expressions and minimize (parenthesis pairs, operators);
                  gpu_max is ignored because the full space must be checked. */
static int solve_gpu(const Problem *p, int64_t target, int require_all, int concat,
                     int optimize, int device_index, uint32_t chunk, uint64_t gpu_max,
                     int verbose, char *expr, size_t exprsz,
                     double *time_out, uint32_t *scanned_out)
{
    if (p->n > GPU_MAXN) {
        if (verbose) fprintf(stderr, "[gpu] n=%d exceeds GPU_MAXN=%d\n", p->n, GPU_MAXN);
        return 0;
    }
    if (!cl_load()) {
        if (verbose) fprintf(stderr, "[gpu] OpenCL runtime not available\n");
        return 0;
    }
    GpuDev devs[16];
    int nd = find_gpu_devices(devs, 16);
    if (nd <= 0) {
        if (verbose) fprintf(stderr, "[gpu] no OpenCL GPU device found\n");
        return 0;
    }
    if (verbose) {
        for (int i = 0; i < nd; i++)
            fprintf(stderr, "[gpu] device %d: %s, CU=%llu, global=%.1f MiB\n",
                    i, devs[i].name, (unsigned long long)devs[i].cus,
                    (double)devs[i].gmem / (1024.0 * 1024.0));
    }
    if (device_index < 0) {
        int best = 0;
        for (int i = 1; i < nd; i++)
            if (devs[i].cus > devs[best].cus) best = i;
        device_index = best;
    }
    if (device_index >= nd) device_index = nd - 1;

    if (!g_gpu_cache_valid || g_gpu_cache_n != p->n || g_gpu_cache_dev != device_index) {
        if (g_gpu_cache_valid) {
            gpu_free(&g_gpu_cache);
            g_gpu_cache_valid = 0;
        }
        if (!gpu_init(&g_gpu_cache, &devs[device_index], p->n, device_index)) return 0;
        g_gpu_cache_valid = 1;
        g_gpu_cache_n = p->n;
        g_gpu_cache_dev = device_index;
    }
    GpuCtx *g = &g_gpu_cache;

    /* Upload the packed chunk residues for this concrete problem. */
    uint64_t *mods = (uint64_t *)malloc((size_t)g->total_rows * 10u * sizeof(uint64_t));
    if (!mods) return 0;
    build_chunk_mods(g, p->digits, mods);
    cl_int werr = p_clEnqueueWriteBuffer(g->queue, g->chunk_buf, CL_TRUE, 0,
                                         (size_t)g->total_rows * 10u * sizeof(cl_ulong),
                                         mods, 0, NULL, NULL);
    free(mods);
    if (werr != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu] chunk upload failed (%d)\n", werr);
        return 0;
    }

    if (verbose)
        fprintf(stderr, "[gpu] device %d (%s): n=%d concat=%d optimize=%d total work=%llu expressions\n",
                device_index, devs[device_index].name, p->n, concat, optimize,
                (unsigned long long)g->total_work);

    uint32_t target_items = chunk ? chunk : GPU_CHUNK_TARGET_ITEMS;
    uint32_t job_chunk[MAXN + 1];
    for (int m = 1; m <= g->n; m++) {
        uint32_t c = target_items / g->part_cnt[m];
        c = (c / 256u) * 256u;
        if (c < 256u) c = 256u;
        if (c > g->expr_per_part[m]) c = g->expr_per_part[m];
        job_chunk[m] = c;
    }

    uint32_t next_base[MAXN + 1];
    memset(next_base, 0, sizeof(next_base));
    uint64_t shown_total = concat ? g->total_work :
        (uint64_t)g->part_cnt[g->n] * g->expr_per_part[g->n];

    double t0 = now_sec();
    uint64_t scanned = 0;
    int found = 0;
    int budget_hit = 0;
    int best_parens = -1, best_ops = -1;
    uint32_t best_score = 0xFFFFFFFFu;
    char best_expr[512];
    best_expr[0] = 0;

    uint64_t limit = optimize ? shown_total : shown_total;
    if (!optimize && gpu_max > 0 && gpu_max < limit) limit = gpu_max;

    for (;;) {
        int any = 0;
        for (int m = g->n; m >= 1; m--) {
            if (!concat && m != g->n) continue; /* only all-single-digit partitions */
            if (next_base[m] >= g->expr_per_part[m]) continue;
            if (!optimize && scanned >= limit) { budget_hit = 1; break; }
            any = 1;

            uint32_t cnt = g->expr_per_part[m] - next_base[m];
            if (cnt > job_chunk[m]) cnt = job_chunk[m];
            if (!optimize && scanned + (uint64_t)g->part_cnt[m] * cnt > limit) {
                uint64_t rem = limit - scanned;
                uint32_t maxcnt = (uint32_t)(rem / g->part_cnt[m]);
                if (maxcnt == 0) { budget_hit = 1; break; }
                if (maxcnt < cnt) cnt = maxcnt;
            }

            uint32_t res[8];
            memset(res, 0, sizeof(res));
            uint32_t work = g->part_cnt[m] * cnt;
            int got = gpu_launch_job(g, target, require_all, (uint32_t)m,
                                     next_base[m], cnt, optimize, res);
            scanned += work;
            next_base[m] += cnt;

            if (!optimize) {
                if (got) {
                    char tmp[512];
                    int pp = 0, oc = 0;
                    if (decode_candidate(p, g, res[1], res[2], res[3], target, require_all,
                                         tmp, sizeof(tmp), &pp, &oc)) {
                        snprintf(expr, exprsz, "%s", tmp);
                        found = 1;
                        best_parens = pp;
                        best_ops = oc;
                        break;
                    }
                    if (verbose)
                        fprintf(stderr, "[gpu] modular false positive at m=%u row=%u ex=%u, continuing\n",
                                res[1], res[2], res[3]);
                }
            } else if (got) {
                uint64_t packed = ((uint64_t)res[1] << 32) | (uint64_t)res[0];
                uint32_t job_score = (uint32_t)((packed >> 48) & 0xFFFFu);
                if (job_score < best_score) {
                    uint32_t jm = (uint32_t)((packed >> 40) & 0xFu);
                    uint32_t jrow = (uint32_t)((packed >> 31) & 0x1FFu);
                    uint32_t jex = (uint32_t)(packed & 0x7FFFFFFFu);
                    char tmp[512];
                    int pp = 0, oc = 0;
                    if (decode_candidate(p, g, jm, jrow, jex, target, require_all,
                                         tmp, sizeof(tmp), &pp, &oc)) {
                        uint32_t host_score = ((uint32_t)pp << 5) | (uint32_t)oc;
                        if (host_score < best_score) {
                            best_score = host_score;
                            best_parens = pp;
                            best_ops = oc;
                            snprintf(best_expr, sizeof(best_expr), "%s", tmp);
                            found = 1;
                        }
                    } else if (verbose) {
                        fprintf(stderr, "[gpu] modular false positive at m=%u row=%u ex=%u, skipping job result\n",
                                jm, jrow, jex);
                    }
                }
            }
        }
        if (!optimize && (found || budget_hit)) break;
        if (!any) break;
    }

    if (optimize && found) {
        snprintf(expr, exprsz, "%s", best_expr);
    }

    if (time_out) *time_out = now_sec() - t0;
    if (scanned_out) *scanned_out = (uint32_t)scanned;
    if (verbose) {
        fprintf(stderr, "[gpu] scanned=%llu/%llu (%.2f%%) elapsed=%.3fs found=%d",
                (unsigned long long)scanned, (unsigned long long)shown_total,
                shown_total ? 100.0 * (double)scanned / (double)shown_total : 0.0,
                *time_out, found);
        if (found) fprintf(stderr, " paren_pairs=%d operators=%d", best_parens, best_ops);
        fprintf(stderr, "%s\n",
                (!found && !optimize && scanned < shown_total) ? " [gpu budget reached]" : "");
    }
    return found;
}

/* ------------------------------------------------------------------------- */
/* GPU flat scanner: no-parenthesis expressions, one operator-count layer at  */
/* a time.  CPU handles exact verification and all bracket cases.             */
/* ------------------------------------------------------------------------- */
typedef struct {
    cl_context ctx;
    cl_command_queue queue;
    cl_program prog;
    cl_kernel kern;
    cl_mem d_buf, m_buf, cnt_buf, hits_buf;
    GpuDev dev;
} FlatGpu;

static void flat_gpu_free(FlatGpu *g)
{
    if (g->d_buf) p_clReleaseMemObject(g->d_buf);
    if (g->m_buf) p_clReleaseMemObject(g->m_buf);
    if (g->cnt_buf) p_clReleaseMemObject(g->cnt_buf);
    if (g->hits_buf) p_clReleaseMemObject(g->hits_buf);
    if (g->kern) p_clReleaseKernel(g->kern);
    if (g->prog) p_clReleaseProgram(g->prog);
    if (g->queue) p_clReleaseCommandQueue(g->queue);
    if (g->ctx) p_clReleaseContext(g->ctx);
    memset(g, 0, sizeof(*g));
}

static int flat_gpu_init(FlatGpu *g, const GpuDev *dev, int verbose)
{
    memset(g, 0, sizeof(*g));
    g->dev = *dev;
    cl_int err = 0;
    cl_device_id devid = dev->device;
    g->ctx = p_clCreateContext(NULL, 1, &devid, NULL, NULL, &err);
    if (!g->ctx || err != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu-flat] create context failed (%d)\n", (int)err);
        goto fail;
    }
    g->queue = p_clCreateCommandQueue(g->ctx, devid, 0, &err);
    if (!g->queue || err != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu-flat] create queue failed (%d)\n", (int)err);
        goto fail;
    }
    const char *src = CL_FLAT_SRC;
    size_t srclen = strlen(src);
    g->prog = p_clCreateProgramWithSource(g->ctx, 1, &src, &srclen, &err);
    if (!g->prog || err != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu-flat] create program failed (%d)\n", (int)err);
        goto fail;
    }
    err = p_clBuildProgram(g->prog, 1, &devid, "-cl-fast-relaxed-math", NULL, NULL);
    if (err != CL_SUCCESS) {
        if (verbose) {
            char log[8192]; size_t got = 0; log[0] = 0;
            p_clGetProgramBuildInfo(g->prog, devid, CL_PROGRAM_BUILD_LOG, sizeof(log), log, &got);
            fprintf(stderr, "[gpu-flat] build failed (%d):\n%s\n", (int)err, log);
        }
        goto fail;
    }
    g->kern = p_clCreateKernel(g->prog, "solve67_flat", &err);
    if (!g->kern || err != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu-flat] create kernel failed (%d)\n", (int)err);
        goto fail;
    }
    g->d_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_ONLY, 16, NULL, &err);
    if (!g->d_buf || err != CL_SUCCESS) goto fail;
    g->m_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_ONLY, 2048u * 4u, NULL, &err);
    if (!g->m_buf || err != CL_SUCCESS) goto fail;
    g->cnt_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_WRITE, 4, NULL, &err);
    if (!g->cnt_buf || err != CL_SUCCESS) goto fail;
    g->hits_buf = p_clCreateBuffer(g->ctx, CL_MEM_READ_WRITE, 65536u * 4u, NULL, &err);
    if (!g->hits_buf || err != CL_SUCCESS) goto fail;
    return 1;
fail:
    flat_gpu_free(g);
    return 0;
}

static int flat_gpu_hit_expr(const Problem *p, int64_t target, int track, int k,
                             uint32_t mask, uint32_t code,
                             char *out, size_t outsz)
{
    int n = p->n;
    uint32_t used = 0, x = code;
    for (int i = 0; i < k; i++) { used |= 1u << (x & 3u); x >>= 2; }
    if (track && used != 15u) return 0;

    int64_t cval[MAXN];
    int ci = 0, start = 0;
    for (int g = 0; g < n; g++) {
        if (g == n - 1 || ((mask >> g) & 1u)) {
            int64_t v = 0;
            for (int d = start; d <= g; d++) v = v * 10 + p->digits[d];
            cval[ci++] = v;
            start = g + 1;
        }
    }
    Frac tgt = frac_from_int(target);
    if (!flat_exact_ok(cval, k, code, &tgt)) return 0;

    char buf[64];
    int pos = 0;
    x = code;
    for (int g = 0; g < n; g++) {
        buf[pos++] = (char)('0' + p->digits[g]);
        if (g < n - 1 && ((mask >> g) & 1u)) {
            int op = (int)(x & 3u); x >>= 2;
            buf[pos++] = "+-*/"[op];
        }
    }
    buf[pos] = 0;
    if ((size_t)pos >= outsz) return 0;
    strcpy(out, buf);
    return 1;
}

static int solve_gpu_flat(const Problem *p, int64_t target, int track, int concat,
                          int device_index, int k_start, int verbose,
                          char *expr, size_t exprsz,
                          double *time_out, uint32_t *scanned_out)
{
    double t0 = now_sec();
    if (time_out) *time_out = 0.0;
    if (scanned_out) *scanned_out = 0;
    if (g_gpu_abort) return -1;
    if (target < INT32_MIN || target > INT32_MAX) return 0;
    if (!cl_load()) {
        if (verbose) fprintf(stderr, "[gpu-flat] OpenCL runtime not available\n");
        return 0;
    }
    GpuDev devs[16];
    int nd = find_gpu_devices(devs, 16);
    if (nd <= 0) {
        if (verbose) fprintf(stderr, "[gpu-flat] no usable OpenCL GPU\n");
        return 0;
    }
    int idx = device_index;
    if (idx < 0) {
        idx = 0;
        for (int i = 1; i < nd; i++) if (devs[i].cus > devs[idx].cus) idx = i;
    }
    if (idx >= nd) idx = nd - 1;

    FlatGpu g;
    if (!flat_gpu_init(&g, &devs[idx], verbose)) return 0;
    if (verbose) fprintf(stderr, "[gpu-flat] device %d: %s\n", idx, devs[idx].name);

    int found = 0, aborted = 0;
    uint32_t scanned = 0;
    uint32_t *hits = NULL;
    int n = p->n, ngaps = n - 1;
    if (k_start < 0) k_start = 0;
    uint8_t d[16];
    for (int i = 0; i < n; i++) d[i] = (uint8_t)p->digits[i];
    cl_int err = p_clEnqueueWriteBuffer(g.queue, g.d_buf, CL_TRUE, 0, (size_t)n, d, 0, NULL, NULL);
    if (err != CL_SUCCESS) {
        if (verbose) fprintf(stderr, "[gpu-flat] upload digits failed (%d)\n", (int)err);
        goto done;
    }

    uint32_t masks[2048];
    uint32_t allparts = 1u << ngaps;
    for (int k = k_start; k <= ngaps && !found && !g_gpu_abort; k++) {
        if (!concat && k != ngaps) continue;
        if (track && k < 4) continue;
        int np = 0;
        for (uint32_t m = 0; m < allparts; m++)
            if (__builtin_popcount(m) == (unsigned)k) masks[np++] = m;
        if (np == 0) continue;
        err = p_clEnqueueWriteBuffer(g.queue, g.m_buf, CL_TRUE, 0,
                                     (size_t)np * 4u, masks, 0, NULL, NULL);
        if (err != CL_SUCCESS) break;
        uint32_t shift = (uint32_t)(2 * k);
        uint32_t total = (uint32_t)np << shift;
        for (uint32_t base = 0; base < total && !found && !g_gpu_abort; base += 1048576u) {
            if (g_gpu_abort) { aborted = 1; break; }
            uint32_t sz = total - base;
            if (sz > 1048576u) sz = 1048576u;
            uint32_t zero = 0;
            err = p_clEnqueueWriteBuffer(g.queue, g.cnt_buf, CL_TRUE, 0, 4, &zero, 0, NULL, NULL);
            if (err != CL_SUCCESS) break;

            cl_uint arg_n = (cl_uint)n, arg_k = (cl_uint)k, arg_shift = (cl_uint)shift;
            cl_uint arg_req = (cl_uint)(track ? 1 : 0), arg_base = (cl_uint)base;
            cl_int arg_target = (cl_int)target;
            err = p_clSetKernelArg(g.kern, 0, sizeof(cl_mem), &g.d_buf);
            err |= p_clSetKernelArg(g.kern, 1, sizeof(cl_mem), &g.m_buf);
            err |= p_clSetKernelArg(g.kern, 2, sizeof(cl_uint), &arg_n);
            err |= p_clSetKernelArg(g.kern, 3, sizeof(cl_uint), &arg_k);
            err |= p_clSetKernelArg(g.kern, 4, sizeof(cl_uint), &arg_shift);
            err |= p_clSetKernelArg(g.kern, 5, sizeof(cl_uint), &arg_req);
            err |= p_clSetKernelArg(g.kern, 6, sizeof(cl_int), &arg_target);
            err |= p_clSetKernelArg(g.kern, 7, sizeof(cl_uint), &arg_base);
            err |= p_clSetKernelArg(g.kern, 8, sizeof(cl_mem), &g.cnt_buf);
            err |= p_clSetKernelArg(g.kern, 9, sizeof(cl_mem), &g.hits_buf);
            if (err != CL_SUCCESS) break;

            size_t gsz = (size_t)sz;
            err = p_clEnqueueNDRangeKernel(g.queue, g.kern, 1, NULL, &gsz, NULL,
                                           0, NULL, NULL);
            if (err != CL_SUCCESS) {
                if (verbose) fprintf(stderr, "[gpu-flat] launch failed (%d)\n", (int)err);
                break;
            }
            uint32_t cnt = 0;
            err = p_clEnqueueReadBuffer(g.queue, g.cnt_buf, CL_TRUE, 0, 4, &cnt, 0, NULL, NULL);
            if (err != CL_SUCCESS) break;
            scanned += sz;
            if (cnt) {
                uint32_t take = cnt < 65536u ? cnt : 65536u;
                if (!hits) hits = (uint32_t *)malloc(65536u * 4u);
                if (hits) {
                    err = p_clEnqueueReadBuffer(g.queue, g.hits_buf, CL_TRUE, 0,
                                                (size_t)take * 4u, hits, 0, NULL, NULL);
                    if (err != CL_SUCCESS) break;
                    for (uint32_t h = 0; h < take && !found; h++) {
                        uint32_t ix = hits[h];
                        uint32_t opmask = shift ? ((1u << shift) - 1u) : 0u;
                        uint32_t code = ix & opmask;
                        uint32_t pi = ix >> shift;
                        if (pi >= (uint32_t)np) continue;
                        if (flat_gpu_hit_expr(p, target, track, k, masks[pi], code,
                                              expr, exprsz)) {
                            found = 1;
                        }
                    }
                }
            }
        }
    }
done:
    free(hits);
    if (g_gpu_abort) aborted = 1;
    if (time_out) *time_out = now_sec() - t0;
    if (scanned_out) *scanned_out = scanned;
    flat_gpu_free(&g);
    if (verbose)
        fprintf(stderr, "[gpu-flat] %s scanned=%u elapsed=%.3fs\n",
                found ? "found" : (aborted ? "aborted" : "exhausted"),
                scanned, time_out ? *time_out : 0.0);
    cl_unload();
    return found ? 1 : (aborted ? -1 : 0);
}

/* ------------------------------------------------------------------------- */
/* Fused optimize mode: CPU + GPU share the no-parenthesis search, while the  */
/* exact CPU cost DP handles parenthesis cases.                               */
/* ------------------------------------------------------------------------- */
typedef struct {
    int ok;
    int via_flat;
    int via_gpu;
    int via_gpu_flat;
    int via_impossible;
    int fusion;
    char expr[512];
    double time_sec;
    uint32_t scanned;
} OptResult;

#ifdef _WIN32
typedef struct {
    const Problem *p;
    int64_t target;
    int track, concat, device, verbose;
    char cpu_expr[512];
    int cpu_ok;
    char gpu_expr[512];
    int gpu_ok;
    uint32_t gpu_scanned;
    volatile LONG winner;   /* 0 none, 1 CPU, 2 GPU */
} FusionState;

static DWORD WINAPI fusion_gpu_thread(LPVOID param)
{
    FusionState *st = (FusionState *)param;
    double dt = 0.0;
    uint32_t scanned = 0;
    int got = solve_gpu_flat(st->p, st->target, st->track, st->concat, st->device,
                             0, st->verbose, st->gpu_expr, sizeof(st->gpu_expr),
                             &dt, &scanned);
    st->gpu_scanned = scanned;
    if (got == 1) {
        st->gpu_ok = 1;
        if (InterlockedCompareExchange(&st->winner, 2, 0) == 0) {
            set_abort_flag(&g_cpu_abort, 1);
        }
    }
    return 0;
}
#endif

static void solve_optimize(const Problem *p, int64_t target, int track, int concat,
                           int use_gpu, int gpu_device, int verbose, OptResult *r)
{
    memset(r, 0, sizeof(*r));
    set_abort_flag(&g_cpu_abort, 0);
    set_abort_flag(&g_gpu_abort, 0);
    double t0 = now_sec();
    int n = p->n;
    int target32 = (target >= INT32_MIN && target <= INT32_MAX);
    int fusion_candidate = (use_gpu && n > CPU_OPT_DP_FIRST_MAXN &&
                            n <= GPU_MAXN && target32);

    if (!fusion_candidate) {
        double t_flat = 0.0;
        if (solve_cpu_flat(p, target, track, concat,
                           r->expr, sizeof(r->expr), verbose, &t_flat)) {
            r->ok = 1;
            r->via_flat = 1;
            r->time_sec = now_sec() - t0;
            return;
        }
        int value_state = 0;
        if (n >= 8) value_state = value_probe(p, target, 650000);
        if (value_state == 1) {
            r->via_impossible = 1;
            r->time_sec = now_sec() - t0;
            return;
        }
        double dt = 0.0;
        if (solve_cpu(p, target, track, concat, 1, r->expr, sizeof(r->expr),
                      verbose, &dt, NULL))
            r->ok = 1;
        r->time_sec = now_sec() - t0;
        return;
    }

    int zeros = 0;
    for (int i = 0; i < n; i++) if (p->digits[i] == 0) zeros++;
    if (zeros >= 4) {
        int value_state = value_probe(p, target, 650000);
        if (value_state == 1) {
            r->via_impossible = 1;
            r->time_sec = now_sec() - t0;
            return;
        }
        if (value_state == 2) {
            double t_flat = 0.0;
            if (solve_cpu_flat(p, target, track, concat, r->expr, sizeof(r->expr),
                               verbose, &t_flat)) {
                r->ok = 1;
                r->via_flat = 1;
                r->time_sec = now_sec() - t0;
                return;
            }
            double dt = 0.0;
            if (solve_cpu(p, target, track, concat, 1, r->expr, sizeof(r->expr),
                          verbose, &dt, NULL))
                r->ok = 1;
            r->time_sec = now_sec() - t0;
            return;
        }
    }

    /* GPU enumerates no-parenthesis expressions while the exact CPU cost DP
       searches all parenthesis forms; whichever proves the optimum first wins. */
    set_abort_flag(&g_cpu_abort, 0);
    set_abort_flag(&g_gpu_abort, 0);
#ifdef _WIN32
    FusionState st;
    memset(&st, 0, sizeof(st));
    st.p = p;
    st.target = target;
    st.track = track;
    st.concat = concat;
    st.device = gpu_device;
    st.verbose = verbose;
    HANDLE th = CreateThread(NULL, 0, fusion_gpu_thread, &st, 0, NULL);
    if (th) {
        double dt = 0.0;
        int okcpu = solve_cpu(p, target, track, concat, 1, st.cpu_expr,
                              sizeof(st.cpu_expr), verbose, &dt, NULL);
        st.cpu_ok = okcpu;
        if (InterlockedCompareExchange(&st.winner, 1, 0) == 0)
            set_abort_flag(&g_gpu_abort, 1);
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
        r->fusion = 1;
        if (st.winner == 2) {
            r->ok = st.gpu_ok;
            snprintf(r->expr, sizeof(r->expr), "%s", st.gpu_expr);
            r->via_gpu = 1;
            r->via_gpu_flat = 1;
            r->scanned = st.gpu_scanned;
        } else {
            r->ok = st.cpu_ok;
            snprintf(r->expr, sizeof(r->expr), "%s", st.cpu_expr);
        }
        r->time_sec = now_sec() - t0;
        return;
    }
#endif
    {
        double dt = 0.0;
        uint32_t scanned = 0;
        int got = solve_gpu_flat(p, target, track, concat, gpu_device, 0,
                                 verbose, r->expr, sizeof(r->expr), &dt, &scanned);
        if (got == 1) {
            r->ok = 1;
            r->via_gpu = 1;
            r->via_gpu_flat = 1;
            r->fusion = 1;
            r->scanned = scanned;
            r->time_sec = now_sec() - t0;
            return;
        }
        double dt2 = 0.0;
        if (solve_cpu(p, target, track, concat, 1, r->expr, sizeof(r->expr),
                      verbose, &dt2, NULL))
            r->ok = 1;
        r->fusion = 1;
        r->time_sec = now_sec() - t0;
    }
}

#ifndef SOLVE67_LIBRARY
/* ------------------------------------------------------------------------- */
/* CLI                                                                        */
/* ------------------------------------------------------------------------- */
static void usage(const char *prog)
{
    fprintf(stderr,
"Usage: %s [options] <digits> [digits...]\n"
"  Solve ordered 67-point puzzles: insert + - * / and parentheses, keep the\n"
"  digit order, use every digit once, make the target (default 67). Adjacent\n"
"  digits may be concatenated into a multi-digit number (default).\n"
"\n"
"Options:\n"
"  -t, --target N       target value (default 67)\n"
"  -a, --all-ops        require all four operators + - * / (DEFAULT)\n"
"      --any-ops        allow any subset of the four operators\n"
"      --concat         allow adjacent digits to form one number (DEFAULT)\n"
"      --no-concat      every digit must be a separate one-digit number\n"
"  -m, --min-symbols    minimize parentheses first, then operators (DEFAULT;\n"
"                       full GPU scan, slower but finds the least-symbol form)\n"
"      --any-solution   stop at the first valid solution (fastest)\n"
"  -g, --gpu            use OpenCL GPU fast scan first (DEFAULT: auto)\n"
"      --gpu-device N   select OpenCL GPU index (default: most compute units)\n"
"      --gpu-chunk N    target work-items per kernel launch (default 1048576)\n"
"      --gpu-max N      max expressions to scan on GPU (default 134217728,\n"
"                       0 = unlimited; CPU DP fallback handles the rest)\n"
"      --cpu-only       never use OpenCL (pure exact CPU DP)\n"
"  -q, --quiet          less diagnostics\n"
"  -s, --stats          print CPU DP diagnostics to stderr\n"
"  -h, --help           show this help\n"
"\n"
"Input digits may also be given as a file with one puzzle per line\n"
"(- for stdin).  Examples:\n"
"  %s 3587909523\n"
"  %s --cpu-only 1111111111\n"
"  %s --any-ops 1234567890\n",
        prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
    int64_t target = 67;
    int track = 1;          /* require all four operators by default */
    int concat = 1;         /* allow multi-digit chunks by default */
    int optimize = 1;       /* minimize parentheses, then operators (GPU full scan) */
    int use_gpu = 1; /* default: try discrete/OpenCL GPU, CPU fallback */
    int gpu_device = -1;
    uint32_t chunk = 1048576; /* target work-items per GPU launch */
    uint64_t gpu_max = GPU_DEFAULT_MAX;
    int quiet = 0, stats = 0;
    const char *inputs[256];
    int ninputs = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else if (!strcmp(a, "-a") || !strcmp(a, "--all-ops")) track = 1;
        else if (!strcmp(a, "--any-ops")) track = 0;
        else if (!strcmp(a, "--concat")) concat = 1;
        else if (!strcmp(a, "--no-concat")) concat = 0;
        else if (!strcmp(a, "-m") || !strcmp(a, "--min-symbols")) optimize = 1;
        else if (!strcmp(a, "--any-solution")) optimize = 0;
        else if (!strcmp(a, "-g") || !strcmp(a, "--gpu")) use_gpu = 1;
        else if (!strcmp(a, "--cpu-only")) use_gpu = 0;
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) quiet = 1;
        else if (!strcmp(a, "-s") || !strcmp(a, "--stats")) stats = 1;
        else if (!strcmp(a, "-t") || !strcmp(a, "--target")) {
            if (++i >= argc) { fprintf(stderr, "missing value for %s\n", a); return 2; }
            target = strtoll(argv[i], NULL, 10);
        } else if (!strcmp(a, "--gpu-device")) {
            if (++i >= argc) { fprintf(stderr, "missing value for %s\n", a); return 2; }
            gpu_device = atoi(argv[i]);
        } else if (!strcmp(a, "--gpu-chunk")) {
            if (++i >= argc) { fprintf(stderr, "missing value for %s\n", a); return 2; }
            long v = strtol(argv[i], NULL, 10);
            if (v < 256) v = 256;
            chunk = (uint32_t)v;
        } else if (!strcmp(a, "--gpu-max")) {
            if (++i >= argc) { fprintf(stderr, "missing value for %s\n", a); return 2; }
            long long v = strtoll(argv[i], NULL, 10);
            gpu_max = (v < 0) ? 0 : (uint64_t)v;
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "unknown option: %s\n", a);
            usage(argv[0]);
            return 2;
        } else {
            if (ninputs >= (int)(sizeof(inputs) / sizeof(inputs[0]))) {
                fprintf(stderr, "too many input arguments\n"); return 2;
            }
            inputs[ninputs++] = a;
        }
    }

    if (ninputs == 0) { usage(argv[0]); return 2; }
    init_with_op();

    /* If a single argument names a file (or '-'), read one puzzle per line. */
    Problem problems[4096];
    int nprob = 0;
    for (int ii = 0; ii < ninputs; ii++) {
        const char *arg = inputs[ii];
        FILE *fp = NULL;
        int is_file = 0;
        if (!strcmp(arg, "-")) { fp = stdin; is_file = 1; }
        else {
            FILE *f = fopen(arg, "r");
            if (f) { fp = f; is_file = 1; }
        }
        if (is_file) {
            char line[512];
            while (fgets(line, sizeof(line), fp)) {
                char *p = line;
                while (*p && isspace((unsigned char)*p)) p++;
                if (!*p || *p == '#') continue;
                /* trim at whitespace/comment */
                char *e = p;
                while (*e && !isspace((unsigned char)*e) && *e != '#') e++;
                *e = 0;
                if (nprob >= (int)(sizeof(problems) / sizeof(problems[0]))) {
                    fprintf(stderr, "too many problems\n"); break;
                }
                if (!parse_digits(p, &problems[nprob])) {
                    fprintf(stderr, "invalid digit string: %s\n", p);
                    continue;
                }
                nprob++;
            }
            if (fp != stdin) fclose(fp);
        } else {
            if (nprob >= (int)(sizeof(problems) / sizeof(problems[0]))) {
                fprintf(stderr, "too many problems\n"); break;
            }
            if (!parse_digits(arg, &problems[nprob])) {
                fprintf(stderr, "invalid digit string: %s\n", arg);
                continue;
            }
            nprob++;
        }
    }
    if (nprob == 0) { fprintf(stderr, "no valid problems\n"); return 2; }

    int solved = 0, failed = 0;
    int verbose = (!quiet) || stats;

    for (int pi = 0; pi < nprob; pi++) {
        Problem *p = &problems[pi];
        char expr[512]; expr[0] = 0;
        int ok = 0;
        int via_gpu = 0;
        int via_flat = 0;
        int via_gpu_flat = 0;
        double tg = 0.0, tc = 0.0;
        uint32_t scanned = 0;
        uint64_t combos = 0;
        double t_problem = now_sec();

        if (optimize) {
            OptResult r;
            solve_optimize(p, target, track, concat, use_gpu, gpu_device, verbose, &r);
            ok = r.ok;
            via_flat = r.via_flat;
            via_gpu = r.via_gpu;
            via_gpu_flat = r.via_gpu_flat;
            scanned = r.scanned;
            if (r.expr[0]) snprintf(expr, sizeof(expr), "%s", r.expr);
        } else {
            if (use_gpu && p->n <= GPU_MAXN) {
                double t0 = now_sec();
                if (solve_gpu(p, target, track, concat, 0, gpu_device, chunk, gpu_max, verbose,
                              expr, sizeof(expr), &tg, &scanned)) {
                    ok = 1; via_gpu = 1;
                    tg = now_sec() - t0;
                } else {
                    if (verbose) fprintf(stderr, "[gpu] no solution found by GPU scan; running exact CPU DP fallback\n");
                }
            }
            if (!ok) {
                ok = solve_cpu(p, target, track, concat, 0, expr, sizeof(expr), verbose, &tc, &combos);
            }
        }

        if (ok) {
            solved++;
            int pp = 0, oc = 0;
            expr_symbol_stats(expr, &pp, &oc);
            printf("%s = %lld    ; digits=%s ops=%s parens=%d operators=%d source=%s time=%.3fms\n",
                   expr, (long long)target, p->label,
                   track ? "all-four" : "any", pp, oc,
                   via_flat ? "cpu-flat" :
                   (via_gpu_flat ? "gpu-flat" : (via_gpu ? "gpu" : "cpu-dp")),
                   (now_sec() - t_problem) * 1000.0);
        } else {
            failed++;
            printf("NO SOLUTION   ; digits=%s target=%lld ops=%s time=%.3fms\n",
                   p->label, (long long)target, track ? "all-four" : "any",
                   (now_sec() - t_problem) * 1000.0);
        }
        fflush(stdout);
    }

    gpu_shutdown();
    cl_unload();
    if (nprob > 1) {
        printf("summary: %d solved, %d unsolved, %d total\n", solved, failed, nprob);
    }
    return failed ? 1 : 0;
}
#endif /* SOLVE67_LIBRARY */

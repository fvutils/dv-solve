/**
 * dvs_text.c -- the text form of a problem image (docs/text_form.md): a
 * printer, dvs_problem_write_text(), and a parser, dvs_problem_parse_text(),
 * which builds the image through the builder. Needs only libc: compiled into
 * the writer and the runtime.
 *
 * The printer lists the records of the image (variables, constraints,
 * arrays, ...) in pool order, which is the order the builder calls made
 * them, and each record's expressions children first. The parser makes the
 * builder calls in the order it reads them, so an image built in that order
 * comes back byte for byte. A node that more than one parent reaches is
 * printed once, labelled (%N=expr), and named by its label (%N) after that,
 * so the parsed image keeps the image's sharing.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dvs_builder.h"
#include "dvs_problem.h"
#include "dvs_sv.h"           /* DVS_SV_MAX_DEPTH */

#define POOL_HDR   ((uint32_t)sizeof(dvs_pool_t))
#define MAX_DEPTH  DVS_SV_MAX_DEPTH   /* the nesting dvs_problem_validate allows */

/* Operator spellings, by dvs_binop_t and dvs_unop_t. */
static const char *const _binop[] = {
    "+", "-", "*", "/", "%", "&", "|", "^", "<<", ">>",
    "==", "!=", "<", "<=", ">", ">=", "&&", "||", ">>>",
    "<u", "<=u", ">u", ">=u", "<s", "<=s", ">s", ">=s",
    "/u", "%u", "/s", "%s", "mods", ">>l",
};
_Static_assert(sizeof _binop / sizeof _binop[0] == DVS_BIN_LSHR + 1, "a name per binop");
static const char *const _unop[] = { "-", "!", "~" };

/* The reductions (EXPR_REDUCE), by operator. */
static const char *_reduce_name(uint32_t op) {
    switch (op) {
    case DVS_BIN_ADD:  return ".sum";
    case DVS_BIN_MUL:  return ".product";
    case DVS_BIN_BAND: return ".and";
    case DVS_BIN_BOR:  return ".or";
    case DVS_BIN_BXOR: return ".xor";
    default:           return NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Shared helpers                                                      */
/* ------------------------------------------------------------------ */

static int _is_digit(int c) { return c >= '0' && c <= '9'; }
static int _is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

/* A name printed without bars: a simple SystemVerilog identifier that does
 * not read as a type (u8, s32). */
static int _plain_name(const char *s, size_t n) {
    if (n == 0 || !_is_alpha((unsigned char)s[0])) return 0;
    for (size_t i = 1; i < n; i++) {
        int c = (unsigned char)s[i];
        if (!_is_alpha(c) && !_is_digit(c) && c != '$') return 0;
    }
    if ((s[0] == 'u' || s[0] == 's') && n > 1) {
        size_t i = 1;
        while (i < n && _is_digit((unsigned char)s[i])) i++;
        if (i == n) return 0;
    }
    return 1;
}

/* The width of the node at `node`, as far as the node itself says: a
 * variable's, a sized constant's, the result of a conversion or a slice, an
 * array element's; 0 when it takes more than one node to tell. The printer
 * leaves out a width this gives; the parser reads it back the same way. */
static uint32_t _shallow_width(const void *node, const uint32_t *vw, uint32_t nv,
                               const uint32_t *aw, uint32_t na) {
    switch (*(const uint32_t *)node) {
    case EXPR_CONST:      return ((const ExprConst *)node)->width;
    case EXPR_CONST_WIDE: return ((const ExprConstWide *)node)->width;
    case EXPR_VAR: {
        uint32_t id = ((const ExprVar *)node)->var_id;
        return id < nv ? vw[id] : 0;
    }
    case EXPR_EXTEND:     return ((const ExprExtend *)node)->to_bits;
    case EXPR_SV_CAST:    return ((const ExprSvCast *)node)->to_bits;
    case EXPR_CAST:       return ((const ExprCast *)node)->to_bits;
    case EXPR_EXTRACT: {
        const ExprExtract *e = node;
        return e->hi_bit >= e->lo_bit ? e->hi_bit - e->lo_bit + 1 : 0;
    }
    case EXPR_ELEM: {
        uint32_t id = ((const ExprElem *)node)->array_id;
        return id < na ? aw[id] : 0;
    }
    case EXPR_ARRAY_SIZE:
    case EXPR_LOOP_INDEX: return 32;
    default:              return 0;
    }
}

/* The bounds a variable gets when the text gives none: its type's range,
 * clamped to int64 (the image does not bound a variable over 64 bits). */
static void _default_bounds(uint32_t w, int s, int64_t *lo, int64_t *hi) {
    if (w == 0) { *lo = *hi = 0; return; }
    if (w < 64) {
        if (s) { *lo = -((int64_t)1 << (w - 1)); *hi = ((int64_t)1 << (w - 1)) - 1; }
        else   { *lo = 0; *hi = (int64_t)(((uint64_t)1 << w) - 1); }
    } else if (s) {
        *lo = INT64_MIN; *hi = INT64_MAX;
    } else {
        *lo = 0; *hi = w == 64 ? -1 : INT64_MAX;
    }
}

/* A growable byte buffer. */
typedef struct {
    char  *s;
    size_t n, cap;
    int    oom;
} sb_t;

static int sb_grow(sb_t *b, size_t add) {
    if (b->oom) return -1;
    if (b->n + add + 1 <= b->cap) return 0;
    size_t c = b->cap ? b->cap : 1024;
    while (c < b->n + add + 1) c *= 2;
    char *s = realloc(b->s, c);
    if (!s) { b->oom = 1; return -1; }
    b->s = s; b->cap = c;
    return 0;
}
static void sb_put(sb_t *b, const char *s, size_t n) {
    if (sb_grow(b, n)) return;
    memcpy(b->s + b->n, s, n);
    b->n += n;
}
static void sb_puts(sb_t *b, const char *s) { sb_put(b, s, strlen(s)); }
static void sb_ch(sb_t *b, char c) {
    if (b->n + 2 <= b->cap) { b->s[b->n++] = c; return; }
    sb_put(b, &c, 1);
}
static void sb_u64(sb_t *b, uint64_t v) {
    char t[24];
    int i = 24;
    do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    sb_put(b, t + i, (size_t)(24 - i));
}
static void sb_i64(sb_t *b, int64_t v) {
    if (v < 0) { sb_ch(b, '-'); sb_u64(b, (uint64_t)0 - (uint64_t)v); }
    else sb_u64(b, (uint64_t)v);
}
static void sb_hex(sb_t *b, uint64_t v, int digits) {   /* digits 0: minimal */
    static const char hx[] = "0123456789abcdef";
    char t[16];
    int n = 0;
    do { t[n++] = hx[v & 15]; v >>= 4; } while (v || n < digits);
    while (n) sb_ch(b, t[--n]);
}
/* `s` between `q` delimiters, escaping the delimiter, '\' and control bytes. */
static void sb_quoted(sb_t *b, const char *s, size_t n, char q) {
    sb_ch(b, q);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == (unsigned char)q || c == '\\') { sb_ch(b, '\\'); sb_ch(b, (char)c); }
        else if (c == '\n') sb_puts(b, "\\n");
        else if (c == '\t') sb_puts(b, "\\t");
        else if (c < 0x20 || c == 0x7f) { sb_puts(b, "\\x"); sb_hex(b, c, 2); }
        else sb_ch(b, (char)c);
    }
    sb_ch(b, q);
}

/* A string-keyed hash table (open addressing) of uint32_t values. */
typedef struct { const char *s; uint32_t n; uint32_t val; } hent_t;
typedef struct { hent_t *t; uint32_t mask, count; } htab_t;

static uint32_t _hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}
static hent_t *ht_slot(const htab_t *h, const char *s, size_t n) {
    for (uint32_t i = _hash(s, n) & h->mask;; i = (i + 1) & h->mask) {
        hent_t *e = &h->t[i];
        if (!e->s || (e->n == n && !memcmp(e->s, s, n))) return e;
    }
}
static const hent_t *ht_get(const htab_t *h, const char *s, size_t n) {
    if (!h->t) return NULL;
    const hent_t *e = ht_slot(h, s, n);
    return e->s ? e : NULL;
}
/* Insert (the key is not copied: it must outlive the table). -1 on OOM, 1 if
 * the key is there already. */
static int ht_put(htab_t *h, const char *s, size_t n, uint32_t val) {
    if (!h->t || (h->count + 1) * 2 > h->mask + 1) {
        uint32_t cap = h->t ? (h->mask + 1) * 2 : 64;
        hent_t *t = calloc(cap, sizeof *t);
        if (!t) return -1;
        htab_t nh = { t, cap - 1, 0 };
        for (uint32_t i = 0; h->t && i <= h->mask; i++)
            if (h->t[i].s) { *ht_slot(&nh, h->t[i].s, h->t[i].n) = h->t[i]; nh.count++; }
        free(h->t);
        *h = nh;
    }
    hent_t *e = ht_slot(h, s, n);
    if (e->s) return 1;
    e->s = s; e->n = (uint32_t)n; e->val = val;
    h->count++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* The printer                                                         */
/* ------------------------------------------------------------------ */

/* The records of the image, printed in pool order. */
enum {
    R_VAR, R_ARRAY, R_ARRAY_IMPORT, R_ARRAY_EXPORT, R_EXPORT, R_IMPORT,
    R_CONS, R_SOFT, R_DIST, R_SOURCE, R_ALLDIFF, R_BEFORE, R_FOREACH
};
typedef struct { uint32_t at, type; dvs_expr_t ref, owner; } rec_t;

typedef struct { dvs_expr_t spec; uint32_t ix; } cix_t;

typedef struct {
    const dvs_problem_t   *p;
    const uint8_t         *pool;    /* refs are offsets from here */
    uint32_t               used;    /* bytes after the pool header */
    sb_t                   o;
    uint32_t              *cnt;     /* references to each node slot */
    uint32_t              *lab;     /* its label + 1, once printed */
    uint32_t               n_lab;
    uint32_t               nv, na;  /* variable / array id ranges */
    uint32_t              *vw, *aw; /* widths by id */
    uint32_t              *vpos, *apos; /* declaration position by id */
    char                 **vname, **aname; /* printed names by id */
    const dvs_text_meta_t *meta;
    cix_t                 *cix;     /* meta->cons sorted by spec */
    uint32_t               n_cix;
    rec_t                 *recs;    /* every record */
    uint32_t               n_recs;
    char                  *why;
    size_t                 whylen;
    int                    err;
} wr_t;

#define WNODE(w, r)  ((const void *)((w)->pool + (r)))
#define WSLOT(r)     (((r) - POOL_HDR) / DVS_IMAGE_ALIGN)

static void _werr(wr_t *w, const char *fmt, ...) {
    if (w->err) return;
    w->err = 1;
    if (w->why && w->whylen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(w->why, w->whylen, fmt, ap);
        va_end(ap);
    }
}

static int _ref_ok(const wr_t *w, dvs_expr_t r) {
    return r != EXPR_NULL && r >= POOL_HDR && r % DVS_IMAGE_ALIGN == 0
        && (uint64_t)r + 8 <= (uint64_t)POOL_HDR + w->used;
}

static void _wname(wr_t *w, int array, uint32_t id) {
    char *const *tab = array ? w->aname : w->vname;
    if (id < (array ? w->na : w->nv) && tab[id]) {
        const char *s = tab[id];
        size_t n = strlen(s);
        if (_plain_name(s, n)) sb_put(&w->o, s, n);
        else sb_quoted(&w->o, s, n, '|');
        return;
    }
    sb_ch(&w->o, array ? 'a' : 'v');      /* an id past the table: never valid */
    sb_u64(&w->o, id);
}

static void _wtype(wr_t *w, int s, uint32_t width) {
    sb_ch(&w->o, s ? 's' : 'u');
    sb_u64(&w->o, width);
}

static void _wexpr(wr_t *w, dvs_expr_t r, uint32_t depth);

static void _wkid(wr_t *w, dvs_expr_t r, uint32_t depth) {
    sb_ch(&w->o, ' ');
    _wexpr(w, r, depth + 1);
}

static uint32_t _wsw(const wr_t *w, dvs_expr_t r) {
    return _ref_ok(w, r) ? _shallow_width(WNODE(w, r), w->vw, w->nv, w->aw, w->na) : 0;
}

static void _wconst(wr_t *w, const ExprConst *c) {
    sb_t *o = &w->o;
    if (c->width == 0) {                  /* unsized */
        if (c->is_signed) sb_i64(o, c->value);
        else { sb_puts(o, "'d"); sb_u64(o, (uint64_t)c->value); }
        return;
    }
    sb_u64(o, c->width);
    if (c->is_signed) {
        sb_puts(o, "'sd");
        sb_i64(o, dvs_const_wrap(c->value, c->width, 1));
    } else {
        sb_puts(o, "'d");
        uint64_t v = (uint64_t)c->value;
        if (c->width < 64) v &= ((uint64_t)1 << c->width) - 1;
        sb_u64(o, v);
    }
}

static void _wconst_wide(wr_t *w, const ExprConstWide *c) {
    sb_t *o = &w->o;
    sb_u64(o, c->width);
    sb_puts(o, c->is_signed ? "'sh" : "'h");
    uint32_t top = c->n_limbs;
    while (top > 1 && c->limbs[top - 1] == 0) top--;
    sb_hex(o, c->limbs[top - 1], 0);
    for (uint32_t i = top - 1; i-- > 0;) sb_hex(o, c->limbs[i], 16);
}

static void _wexpr(wr_t *w, dvs_expr_t r, uint32_t depth) {
    sb_t *o = &w->o;
    if (w->err) return;
    if (!_ref_ok(w, r)) { _werr(w, "an expression reference (%u) is out of range", r); return; }
    if (depth > MAX_DEPTH) { _werr(w, "an expression is nested over %u deep", MAX_DEPTH); return; }
    uint32_t s = WSLOT(r);
    if (w->cnt[s] > 1) {
        sb_ch(o, '%');
        if (w->lab[s]) { sb_u64(o, w->lab[s] - 1); return; }
        w->lab[s] = ++w->n_lab;
        sb_u64(o, w->n_lab - 1);
        sb_ch(o, '=');
    }
    const void *n = WNODE(w, r);
    switch (*(const uint32_t *)n) {
    case EXPR_CONST:      _wconst(w, n); return;
    case EXPR_CONST_WIDE: _wconst_wide(w, n); return;
    case EXPR_VAR:        _wname(w, 0, ((const ExprVar *)n)->var_id); return;
    case EXPR_BINARY: {
        const ExprBinary *e = n;
        sb_ch(o, '(');
        sb_puts(o, e->op <= DVS_BIN_LSHR ? _binop[e->op] : "?op");
        _wkid(w, e->lhs, depth); _wkid(w, e->rhs, depth);
        break;
    }
    case EXPR_UNARY: {
        const ExprUnary *e = n;
        sb_ch(o, '(');
        sb_puts(o, e->op <= DVS_UN_INVERT ? _unop[e->op] : "?op");
        _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_ITE: {
        const ExprITE *e = n;
        sb_puts(o, "(?");
        _wkid(w, e->cond, depth); _wkid(w, e->then_e, depth); _wkid(w, e->else_e, depth);
        break;
    }
    case EXPR_IN_RANGE: {
        const ExprInRange *e = n;
        sb_puts(o, "(range");
        _wkid(w, e->value, depth); _wkid(w, e->lo, depth); _wkid(w, e->hi, depth);
        break;
    }
    case EXPR_IN_SET: {
        const ExprInSet *e = n;
        const dvs_expr_t *el = (const dvs_expr_t *)(e + 1);
        sb_puts(o, "(inside");
        _wkid(w, e->value, depth);
        for (uint32_t i = 0; i < e->n_elems; i++) _wkid(w, el[i], depth);
        break;
    }
    case EXPR_IN_RANGES: {
        const ExprInRanges *e = n;
        const dvs_expr_t *lo = (const dvs_expr_t *)(e + 1), *hi = lo + e->n_ranges;
        sb_puts(o, "(ranges");
        _wkid(w, e->value, depth);
        for (uint32_t i = 0; i < e->n_ranges; i++) {
            sb_puts(o, " [");
            _wexpr(w, lo[i], depth + 1);
            _wkid(w, hi[i], depth);
            sb_ch(o, ']');
        }
        break;
    }
    case EXPR_EXTEND: {
        const ExprExtend *e = n;
        sb_puts(o, e->sign_extend ? "(sext " : "(zext ");
        if (_wsw(w, e->operand) != e->from_bits) { sb_u64(o, e->from_bits); sb_ch(o, ' '); }
        sb_u64(o, e->to_bits);
        _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_SV_CAST: {
        const ExprSvCast *e = n;
        sb_puts(o, e->sign_extend ? "(sext " : "(zext ");
        if (_wsw(w, e->operand) != e->from_bits) { sb_u64(o, e->from_bits); sb_ch(o, ' '); }
        _wtype(w, e->dst_signed, e->to_bits);
        _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_CAST: {
        const ExprCast *e = n;
        sb_puts(o, "(cast ");
        _wtype(w, e->to_signed, e->to_bits);
        _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_EXTRACT: {
        const ExprExtract *e = n;
        sb_puts(o, "([:]");
        _wkid(w, e->operand, depth);
        sb_ch(o, ' '); sb_u64(o, e->hi_bit);
        sb_ch(o, ' '); sb_u64(o, e->lo_bit);
        break;
    }
    case EXPR_CONCAT: {
        const ExprConcat *e = n;
        sb_puts(o, "({}");
        if (_wsw(w, e->lo) != e->lo_width) { sb_ch(o, ' '); sb_u64(o, e->lo_width); }
        _wkid(w, e->hi, depth); _wkid(w, e->lo, depth);
        break;
    }
    case EXPR_SUM: {
        const ExprSum *e = n;
        const dvs_expr_t *t = (const dvs_expr_t *)(e + 1);
        sb_puts(o, "(sum");
        _wkid(w, e->result, depth);
        for (uint32_t i = 0; i < e->n_vars; i++) _wkid(w, t[i], depth);
        break;
    }
    case EXPR_REACH: {
        /* (reach L F [refs..] [state fields..] [from label to ..]) */
        const ExprReach *e = n;
        const dvs_expr_t *t = dvs_reach_refs(e);
        const int64_t *st = dvs_reach_states(e), *lb = dvs_reach_labels(e);
        const uint32_t *fr = dvs_reach_from(e), *to = dvs_reach_to(e);
        sb_puts(o, "(reach "); sb_u64(o, e->n_layers); sb_ch(o, ' '); sb_u64(o, e->n_fields);
        sb_puts(o, " [");
        for (uint64_t i = 0; i < dvs_reach_n_refs(e); i++) _wkid(w, t[i], depth);
        sb_puts(o, " ] [");
        for (uint64_t i = 0; i < (uint64_t)e->n_states * e->n_fields; i++) {
            sb_ch(o, ' '); sb_i64(o, st[i]);
        }
        sb_puts(o, " ] [");
        for (uint32_t i = 0; i < e->n_edges; i++) {
            sb_ch(o, ' '); sb_u64(o, fr[i]); sb_ch(o, ' '); sb_i64(o, lb[i]);
            sb_ch(o, ' '); sb_u64(o, to[i]);
        }
        sb_puts(o, " ]");
        break;
    }
    case EXPR_COUNTONES: {
        const ExprCountones *e = n;
        sb_puts(o, "($countones");
        _wkid(w, e->result, depth); _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_CLOG2: {
        const ExprClog2 *e = n;
        sb_puts(o, "($clog2");
        _wkid(w, e->result, depth); _wkid(w, e->operand, depth);
        break;
    }
    case EXPR_ARRAY_SELECT: {
        const ExprArraySelect *e = n;
        sb_puts(o, "(select ");
        _wname(w, 0, e->base_var_id);
        sb_ch(o, ' '); sb_u64(o, e->n_elems);
        _wkid(w, e->result, depth); _wkid(w, e->index, depth);
        break;
    }
    case EXPR_ARRAY_SIZE:
        sb_puts(o, "(.size ");
        _wname(w, 1, ((const ExprArraySize *)n)->array_id);
        break;
    case EXPR_LOOP_INDEX:
        sb_puts(o, "(idx ");
        sb_u64(o, ((const ExprLoopIndex *)n)->level);
        break;
    case EXPR_ELEM: {
        const ExprElem *e = n;
        sb_puts(o, "([] ");
        _wname(w, 1, e->array_id);
        _wkid(w, e->index, depth);
        break;
    }
    case EXPR_REDUCE: {
        const ExprReduce *e = n;
        const char *nm = _reduce_name(e->op);
        if (!nm) { _werr(w, "a reduction has operator %u", e->op); return; }
        sb_ch(o, '('); sb_puts(o, nm); sb_ch(o, ' ');
        _wname(w, 1, e->array_id);
        sb_ch(o, ' '); sb_u64(o, e->level);
        _wkid(w, e->body, depth);
        break;
    }
    default:
        _werr(w, "expression node at offset %u has kind %u", r, *(const uint32_t *)n);
        return;
    }
    sb_ch(o, ')');
}

/* Count one reference to `r`, from a record. */
static void _wref(wr_t *w, dvs_expr_t r) {
    if (_ref_ok(w, r)) w->cnt[WSLOT(r)]++;
}

/* The references the nodes make to each other: the image's nodes sit below
 * every node that refers to them, so one sweep down the pool, from the
 * nodes the records reach, counts each node's parents (no recursion). */
static void _wcount_nodes(wr_t *w) {
    uint32_t n_slots = w->used / DVS_IMAGE_ALIGN + 1;
    for (uint32_t s = n_slots; s-- > 0;) {
        if (!w->cnt[s]) continue;
        dvs_expr_t r = POOL_HDR + s * DVS_IMAGE_ALIGN;
        image_node_t in;
        if (dvs_image_node(WNODE(w, r), (uint64_t)POOL_HDR + w->used - r, &in)) continue;
        for (uint32_t i = 0; i < in.n_kids; i++)
            if (_ref_ok(w, in.kids[i]) && in.kids[i] < r) w->cnt[WSLOT(in.kids[i])]++;
        for (uint64_t i = 0; i < in.n_more; i++)
            if (_ref_ok(w, in.more[i]) && in.more[i] < r) w->cnt[WSLOT(in.more[i])]++;
    }
}

static void _windent(wr_t *w, uint32_t depth) {
    sb_ch(&w->o, '\n');
    for (uint32_t i = 0; i <= depth; i++) sb_puts(&w->o, "  ");
}

static const dvs_text_cons_t *_wcons(const wr_t *w, dvs_expr_t spec) {
    uint32_t lo = 0, hi = w->n_cix;
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2;
        if (w->cix[m].spec < spec) lo = m + 1; else hi = m;
    }
    return lo < w->n_cix && w->cix[lo].spec == spec ? &w->meta->cons[w->cix[lo].ix] : NULL;
}

/* A constraint's location, source and id. */
static void _wcons_attrs(wr_t *w, dvs_expr_t spec, uint32_t constraint_id) {
    const dvs_text_cons_t *c = _wcons(w, spec);
    if (c && c->line) {
        if (c->file && c->file >= w->meta->n_files) {
            _werr(w, "constraint at %u names file %u of %u", spec, c->file, w->meta->n_files);
            return;
        }
        sb_puts(&w->o, " @");
        if (c->file) { sb_u64(&w->o, c->file); sb_ch(&w->o, ':'); }
        sb_u64(&w->o, c->line);
    }
    if (c && c->source) { sb_ch(&w->o, ' '); sb_quoted(&w->o, c->source, strlen(c->source), '"'); }
    if (constraint_id) { sb_puts(&w->o, " (id "); sb_u64(&w->o, constraint_id); sb_ch(&w->o, ')'); }
}

static void _wpath(wr_t *w, const uint32_t *path, uint32_t n) {
    sb_puts(&w->o, " (");
    for (uint32_t i = 0; i < n; i++) {
        if (i) sb_ch(&w->o, ' ');
        if (path[i] & DVS_PATH_LOOP(0)) {
            sb_puts(&w->o, "(idx ");
            sb_u64(&w->o, path[i] & ~DVS_PATH_LOOP(0));
            sb_ch(&w->o, ')');
        } else {
            sb_u64(&w->o, path[i]);
        }
    }
    sb_ch(&w->o, ')');
}

/* A member of an all-different or an end of a solve-before: a variable id
 * (`node` 0) or expression (`node` 1), or a whole array. */
static void _wmember(wr_t *w, uint32_t m, int node) {
    sb_ch(&w->o, ' ');
    if (m & DVS_ARRAY_MEMBER_BIT) {
        sb_puts(&w->o, "(elems ");
        _wname(w, 1, m & ~DVS_ARRAY_MEMBER_BIT);
        sb_ch(&w->o, ')');
    } else if (node) {
        _wexpr(w, m, 0);
    } else {
        _wname(w, 0, m);
    }
}

static int _rec_cmp(const void *a, const void *b) {
    uint32_t x = ((const rec_t *)a)->at, y = ((const rec_t *)b)->at;
    return x < y ? -1 : x > y;
}

static void _wbody(wr_t *w, dvs_expr_t owner, uint32_t depth);

static void _wforeach(wr_t *w, dvs_expr_t ref, uint32_t depth) {
    const ForeachSpec *fe = WNODE(w, ref);
    sb_puts(&w->o, "(foreach ");
    _wname(w, 1, fe->array_id);
    sb_ch(&w->o, ' ');
    sb_u64(&w->o, fe->level);
    _wbody(w, ref, depth + 1);
    sb_ch(&w->o, ')');
}

static void _wrec(wr_t *w, const rec_t *rc, uint32_t depth) {
    sb_t *o = &w->o;
    const void *n = WNODE(w, rc->ref);
    switch (rc->type) {
    case R_VAR: {
        const VarSpec *v = n;
        sb_puts(o, "(var ");
        _wname(w, 0, v->var_id);
        sb_ch(o, ' ');
        _wtype(w, v->is_signed, v->width);
        if (v->kind == DVS_VAR_AUX) sb_puts(o, " aux");
        else if (v->kind == DVS_VAR_RANDC) sb_puts(o, " randc");
        else if (v->kind == DVS_VAR_STATE) sb_puts(o, " state");
        if (v->order) { sb_puts(o, " (order "); sb_u64(o, v->order); sb_ch(o, ')'); }
        int64_t lo, hi;
        _default_bounds(v->width, v->is_signed, &lo, &hi);
        if (v->lo != lo || v->hi != hi) {
            sb_puts(o, " (bounds "); sb_i64(o, v->lo); sb_ch(o, ' '); sb_i64(o, v->hi);
            sb_ch(o, ')');
        }
        if (v->var_id >= w->nv || w->vpos[v->var_id] != v->var_id) {
            sb_puts(o, " (id "); sb_u64(o, v->var_id); sb_ch(o, ')');
        }
        sb_ch(o, ')');
        break;
    }
    case R_ARRAY: {
        const ArraySpec *a = n;
        sb_puts(o, "(array ");
        _wname(w, 1, a->array_id);
        if (a->slot != DVS_NO_SLOT) {
            sb_puts(o, " (slot "); sb_u64(o, a->slot); sb_ch(o, ')');
        } else {
            sb_ch(o, ' ');
            _wtype(w, a->elem_signed, a->elem_width);
            if (a->kind == DVS_VAR_STATE) sb_puts(o, " state");
        }
        if (a->order) { sb_puts(o, " (order "); sb_u64(o, a->order); sb_ch(o, ')'); }
        if (a->size_random) sb_puts(o, " size_random");
        if (a->array_id >= w->na || w->apos[a->array_id] != a->array_id) {
            sb_puts(o, " (id "); sb_u64(o, a->array_id); sb_ch(o, ')');
        }
        sb_ch(o, ')');
        break;
    }
    case R_ARRAY_IMPORT: {
        const ArraySpec *a = n;
        const ArrayImportSpec *im = WNODE(w, a->import_spec);
        sb_puts(o, "(import_array ");
        _wname(w, 1, a->array_id);
        sb_ch(o, ' '); sb_u64(o, im->export_index);
        _wpath(w, (const uint32_t *)(im + 1), im->n_path);
        sb_ch(o, ')');
        break;
    }
    case R_ARRAY_EXPORT:
        sb_puts(o, "(export_array ");
        _wname(w, 1, ((const ArrayExportSpec *)n)->array_id);
        sb_ch(o, ')');
        break;
    case R_EXPORT:
        sb_puts(o, "(export ");
        _wname(w, 0, ((const ExportSpec *)n)->var_id);
        sb_ch(o, ')');
        break;
    case R_IMPORT: {
        const ImportSpec *im = n;
        sb_puts(o, "(import ");
        _wname(w, 0, im->var_id);
        sb_ch(o, ' '); sb_u64(o, im->export_index);
        _wpath(w, (const uint32_t *)(im + 1), im->n_path);
        sb_ch(o, ')');
        break;
    }
    case R_CONS: {
        const ConstraintSpec *c = n;
        sb_puts(o, "(hard ");
        _wexpr(w, c->root, 0);
        _wcons_attrs(w, rc->ref, c->constraint_id);
        sb_ch(o, ')');
        break;
    }
    case R_SOFT: {
        const SoftSpec *c = n;
        sb_puts(o, "(soft ");
        _wexpr(w, c->root, 0);
        if (c->priority) { sb_puts(o, " (pri "); sb_u64(o, c->priority); sb_ch(o, ')'); }
        _wcons_attrs(w, rc->ref, c->constraint_id);
        sb_ch(o, ')');
        break;
    }
    case R_DIST: {
        const DistSpec *ds = n;
        sb_puts(o, ds->has_exprs ? "(dist_ex " : "(dist ");
        if (ds->index != EXPR_NULL) {
            sb_puts(o, "([] ");
            _wname(w, 1, ds->var_id);
            _wkid(w, ds->index, 0);
            sb_ch(o, ')');
        } else {
            _wname(w, 0, ds->var_id);
        }
        if (ds->has_exprs) {
            if (ds->guard != EXPR_NULL) { sb_puts(o, " (if "); _wexpr(w, ds->guard, 0); sb_ch(o, ')'); }
            const dvs_dist_entry_ex_t *e = (const dvs_dist_entry_ex_t *)(ds + 1);
            for (uint32_t i = 0; i < ds->n_entries; i++) {
                sb_puts(o, e[i].is_per_value ? " (:= " : " (:/ ");
                if (e[i].lo == e[i].hi) _wexpr(w, e[i].lo, 0);
                else { sb_ch(o, '['); _wexpr(w, e[i].lo, 0); _wkid(w, e[i].hi, 0); sb_ch(o, ']'); }
                _wkid(w, e[i].weight, 0);
                sb_ch(o, ')');
            }
        } else {
            const dvs_dist_entry_t *e = (const dvs_dist_entry_t *)(ds + 1);
            for (uint32_t i = 0; i < ds->n_entries; i++) {
                sb_puts(o, e[i].is_per_value ? " (:= " : " (:/ ");
                if (e[i].lo == e[i].hi) sb_i64(o, e[i].lo);
                else { sb_ch(o, '['); sb_i64(o, e[i].lo); sb_ch(o, ' '); sb_i64(o, e[i].hi); sb_ch(o, ']'); }
                sb_ch(o, ' '); sb_u64(o, e[i].weight);
                sb_ch(o, ')');
            }
        }
        sb_ch(o, ')');
        break;
    }
    case R_SOURCE:
    case R_ALLDIFF: {
        uint32_t nm = ((const SourceSpec *)n)->n_vars;
        const uint32_t *m = (const uint32_t *)((const SourceSpec *)n + 1);
        sb_puts(o, rc->type == R_SOURCE ? "(source" : "(unique");
        for (uint32_t i = 0; i < nm; i++) _wmember(w, m[i], 0);
        sb_ch(o, ')');
        break;
    }
    case R_BEFORE: {
        const BeforeSpec *bs = n;
        sb_puts(o, "(before");
        _wmember(w, bs->lhs, 1);
        _wmember(w, bs->rhs, 1);
        sb_ch(o, ')');
        break;
    }
    case R_FOREACH:
        _wforeach(w, rc->ref, depth);
        break;
    }
}

/* The records of foreach `owner` (EXPR_NULL: the top level), in pool order. */
static void _wbody(wr_t *w, dvs_expr_t owner, uint32_t depth) {
    if (depth > DVS_MAX_LOOP_LEVELS + 1) { _werr(w, "foreachs nest too deep"); return; }
    for (uint32_t i = 0; i < w->n_recs && !w->err; i++) {
        if (w->recs[i].owner != owner) continue;
        _windent(w, depth);
        _wrec(w, &w->recs[i], depth);
    }
}

/* Count the references the records make (and, through _wcount_nodes, the
 * nodes), so that a node reached twice gets a label. */
static void _wcount(wr_t *w) {
    for (uint32_t i = 0; i < w->n_recs; i++) {
        const rec_t *rc = &w->recs[i];
        const void *n = WNODE(w, rc->ref);
        switch (rc->type) {
        case R_CONS: _wref(w, ((const ConstraintSpec *)n)->root); break;
        case R_SOFT: _wref(w, ((const SoftSpec *)n)->root); break;
        case R_DIST: {
            const DistSpec *ds = n;
            _wref(w, ds->index);
            if (!ds->has_exprs) break;
            _wref(w, ds->guard);
            const dvs_dist_entry_ex_t *e = (const dvs_dist_entry_ex_t *)(ds + 1);
            for (uint32_t k = 0; k < ds->n_entries; k++) {
                _wref(w, e[k].lo);
                if (e[k].hi != e[k].lo) _wref(w, e[k].hi);
                _wref(w, e[k].weight);
            }
            break;
        }
        case R_BEFORE: {
            const BeforeSpec *bs = n;
            if (!(bs->lhs & DVS_ARRAY_MEMBER_BIT)) _wref(w, bs->lhs);
            if (!(bs->rhs & DVS_ARRAY_MEMBER_BIT)) _wref(w, bs->rhs);
            break;
        }
        default: break;
        }
    }
    _wcount_nodes(w);
}

/* Add the `count` items of the list at `head` as records of `type`, inside
 * foreach `owner` (EXPR_NULL: at top level). */
static int _wlist(wr_t *w, uint32_t cap, dvs_expr_t head, uint32_t count, uint32_t type,
                  dvs_expr_t owner) {
    uint32_t i = 0;
    for (dvs_expr_t r = count ? head : EXPR_NULL; r != EXPR_NULL && i < count; i++) {
        if (w->n_recs == cap || !_ref_ok(w, r)) return -1;
        w->recs[w->n_recs++] = (rec_t){ r, type, r, owner };
        r = *(const dvs_expr_t *)WNODE(w, r);
    }
    return 0;
}

/* The printed name of each variable or array: the given one, made unique;
 * else v<id> / a<id>. */
static int _wnames(wr_t *w, htab_t *seen, int array, sb_t *tmp) {
    const dvs_text_meta_t *m = w->meta;
    uint32_t n = array ? w->na : w->nv;
    char **out = array ? w->aname : w->vname;
    const char *const *given = m ? (array ? m->array_names : m->var_names) : NULL;
    uint32_t n_given = m ? (array ? m->n_array_names : m->n_var_names) : 0;
    for (uint32_t id = 0; id < n; id++) {
        tmp->n = 0;
        const char *g = id < n_given && given ? given[id] : NULL;
        size_t gl = g ? strlen(g) : 0;
        if (gl >= 2 && g[0] == '\\' && g[gl - 1] == ' ') { g++; gl -= 2; }  /* \esc  */
        if (gl) sb_put(tmp, g, gl);
        else { sb_ch(tmp, array ? 'a' : 'v'); sb_u64(tmp, id); }
        size_t base = tmp->n;
        for (uint32_t k = 1; !tmp->oom; k++) {
            if (!ht_get(seen, tmp->s, tmp->n)) break;
            tmp->n = base;
            sb_ch(tmp, '_');
            sb_u64(tmp, k);
        }
        if (tmp->oom) return -1;
        out[id] = malloc(tmp->n + 1);
        if (!out[id]) return -1;
        memcpy(out[id], tmp->s, tmp->n);
        out[id][tmp->n] = 0;
        if (ht_put(seen, out[id], tmp->n, id) < 0) return -1;
    }
    return 0;
}

static int _cix_cmp(const void *a, const void *b) {
    dvs_expr_t x = ((const cix_t *)a)->spec, y = ((const cix_t *)b)->spec;
    return x < y ? -1 : x > y;
}

/* Every record of the image, foreach bodies included. -1 if a list is
 * malformed (the image check has passed, so it is not). */
static int _wcollect(wr_t *w) {
    const dvs_problem_t *p = w->p;
    uint64_t cap = (uint64_t)p->n_vars + p->n_constraints + p->n_sources + p->n_alldiffs
                 + p->n_softs + p->n_dists + 2ull * p->n_arrays + p->n_foreachs + p->n_exports
                 + p->n_imports + p->n_befores + p->n_array_exports;
    /* the foreach bodies */
    uint32_t i = 0;
    for (dvs_expr_t r = p->n_foreachs ? p->foreachs_head : EXPR_NULL;
            r != EXPR_NULL && i < p->n_foreachs; i++) {
        if (!_ref_ok(w, r)) return -1;
        const ForeachSpec *fe = WNODE(w, r);
        cap += (uint64_t)fe->n_constraints + fe->n_softs + fe->n_dists + fe->n_befores;
        r = fe->next;
    }
    if (cap >= UINT32_MAX) return -1;
    w->recs = malloc((size_t)(cap ? cap : 1) * sizeof *w->recs);
    if (!w->recs) return -1;
    const uint32_t c = (uint32_t)cap;
    if (_wlist(w, c, p->vars_head, p->n_vars, R_VAR, EXPR_NULL)
            || _wlist(w, c, p->constraints_head, p->n_constraints, R_CONS, EXPR_NULL)
            || _wlist(w, c, p->softs_head, p->n_softs, R_SOFT, EXPR_NULL)
            || _wlist(w, c, p->dists_head, p->n_dists, R_DIST, EXPR_NULL)
            || _wlist(w, c, p->sources_head, p->n_sources, R_SOURCE, EXPR_NULL)
            || _wlist(w, c, p->allDiff_head, p->n_alldiffs, R_ALLDIFF, EXPR_NULL)
            || _wlist(w, c, p->arrays_head, p->n_arrays, R_ARRAY, EXPR_NULL)
            || _wlist(w, c, p->array_exports_head, p->n_array_exports, R_ARRAY_EXPORT,
                      EXPR_NULL)
            || _wlist(w, c, p->exports_head, p->n_exports, R_EXPORT, EXPR_NULL)
            || _wlist(w, c, p->imports_head, p->n_imports, R_IMPORT, EXPR_NULL)
            || _wlist(w, c, p->befores_head, p->n_befores, R_BEFORE, EXPR_NULL)
            || _wlist(w, c, p->foreachs_head, p->n_foreachs, R_FOREACH, EXPR_NULL))
        return -1;
    uint32_t n_top = w->n_recs;
    for (uint32_t k = 0; k < n_top; k++) {
        rec_t *rc = &w->recs[k];
        if (rc->type == R_ARRAY) {
            const ArraySpec *a = WNODE(w, rc->ref);
            if (a->import_spec != EXPR_NULL) {
                if (w->n_recs == c) return -1;
                w->recs[w->n_recs++] = (rec_t){ a->import_spec, R_ARRAY_IMPORT, rc->ref, EXPR_NULL };
            }
        } else if (rc->type == R_FOREACH) {
            const ForeachSpec *fe = WNODE(w, rc->ref);
            dvs_expr_t f = rc->ref;
            rc->owner = fe->parent;
            if (_wlist(w, c, fe->constraints_head, fe->n_constraints, R_CONS, f)
                    || _wlist(w, c, fe->softs_head, fe->n_softs, R_SOFT, f)
                    || _wlist(w, c, fe->dists_head, fe->n_dists, R_DIST, f)
                    || _wlist(w, c, fe->befores_head, fe->n_befores, R_BEFORE, f))
                return -1;
        }
    }
    qsort(w->recs, w->n_recs, sizeof *w->recs, _rec_cmp);
    return 0;
}

static void _write(wr_t *w) {
    const dvs_problem_t *p = w->p;
    sb_t *o = &w->o;
    w->nv = p->n_vars;
    w->na = p->n_arrays;
    uint32_t n_slots = w->used / DVS_IMAGE_ALIGN + 1;
    w->cnt = calloc(n_slots, sizeof *w->cnt);
    w->lab = calloc(n_slots, sizeof *w->lab);
    w->vw = calloc(w->nv + 1, sizeof *w->vw);
    w->aw = calloc(w->na + 1, sizeof *w->aw);
    w->vpos = calloc(w->nv + 1, sizeof *w->vpos);
    w->apos = calloc(w->na + 1, sizeof *w->apos);
    w->vname = calloc(w->nv + 1, sizeof *w->vname);
    w->aname = calloc(w->na + 1, sizeof *w->aname);
    if (!w->cnt || !w->lab || !w->vw || !w->aw || !w->vpos || !w->apos || !w->vname
            || !w->aname) {
        _werr(w, "out of memory");
        return;
    }
    if (_wcollect(w)) { _werr(w, "a list of the image is malformed, or out of memory"); return; }
    for (uint32_t i = 0; i <= w->nv; i++) w->vpos[i] = UINT32_MAX;
    for (uint32_t i = 0; i <= w->na; i++) w->apos[i] = UINT32_MAX;
    uint32_t vk = 0, ak = 0;
    for (uint32_t i = 0; i < w->n_recs; i++) {
        if (w->recs[i].type == R_VAR) {
            const VarSpec *v = WNODE(w, w->recs[i].ref);
            if (v->var_id < w->nv) { w->vpos[v->var_id] = vk; w->vw[v->var_id] = v->width; }
            vk++;
        } else if (w->recs[i].type == R_ARRAY) {
            const ArraySpec *a = WNODE(w, w->recs[i].ref);
            if (a->array_id < w->na) { w->apos[a->array_id] = ak; w->aw[a->array_id] = a->elem_width; }
            ak++;
        }
    }
    htab_t seen = {0};
    sb_t tmp = {0};
    int rc = _wnames(w, &seen, 0, &tmp) || _wnames(w, &seen, 1, &tmp);
    free(seen.t);
    free(tmp.s);
    if (rc) { _werr(w, "out of memory"); return; }
    if (w->meta && w->meta->n_cons && w->meta->cons) {
        w->cix = malloc(w->meta->n_cons * sizeof *w->cix);
        if (!w->cix) { _werr(w, "out of memory"); return; }
        for (uint32_t i = 0; i < w->meta->n_cons; i++)
            w->cix[i] = (cix_t){ w->meta->cons[i].spec, i };
        w->n_cix = w->meta->n_cons;
        qsort(w->cix, w->n_cix, sizeof *w->cix, _cix_cmp);
    }

    _wcount(w);

    sb_puts(o, "(dvs ");
    sb_u64(o, DVS_TEXT_VERSION);
    if (p->flags & (DVS_PROBLEM_F_EXPLICIT | DVS_PROBLEM_F_SOFT_ITER)) {
        sb_puts(o, " (flags");
        if (p->flags & DVS_PROBLEM_F_EXPLICIT) sb_puts(o, " explicit");
        if (p->flags & DVS_PROBLEM_F_SOFT_ITER) sb_puts(o, " soft-iter");
        sb_ch(o, ')');
    }
    if (p->n_slots) { sb_puts(o, " (slots "); sb_u64(o, p->n_slots); sb_ch(o, ')'); }
    const dvs_text_meta_t *m = w->meta;
    if (m && ((m->n_files && m->files) || m->line)) {
        _windent(w, 0);
        sb_puts(o, "(file");
        for (uint32_t i = 0; m->files && i < m->n_files; i++) {
            const char *f = m->files[i] ? m->files[i] : "";
            sb_ch(o, ' ');
            sb_quoted(o, f, strlen(f), '"');
        }
        if (m->line) { sb_ch(o, ' '); sb_u64(o, m->line); }
        sb_ch(o, ')');
    }
    _wbody(w, EXPR_NULL, 0);
    sb_puts(o, ")\n");
    if (o->oom) _werr(w, "out of memory");
}

int dvs_problem_write_text(const dvs_problem_t *p, size_t size, const dvs_text_meta_t *meta,
                           char *buf, size_t cap, size_t *len, char *why, size_t whylen) {
    if (why && whylen) why[0] = 0;
    if (len) *len = 0;
    if (cap && buf) buf[0] = 0;
    if (!p) {
        if (why && whylen) snprintf(why, whylen, "no problem");
        return -1;
    }
    void *copy = NULL;
    if ((uintptr_t)p % DVS_IMAGE_ALIGN) {
        copy = malloc(size ? size : 1);
        if (!copy) {
            if (why && whylen) snprintf(why, whylen, "out of memory");
            return -1;
        }
        memcpy(copy, p, size);
        p = copy;
    }
    if (dvs_problem_check_image(p, size, why, whylen)) { free(copy); return -1; }
    wr_t w;
    memset(&w, 0, sizeof w);
    w.p = p;
    w.pool = (const uint8_t *)&p->pool;
    w.used = p->pool.used;
    w.meta = meta;
    w.why = why;
    w.whylen = whylen;
    _write(&w);
    int rc = w.err ? -1 : 0;
    if (!rc) {
        if (len) *len = w.o.n;
        if (cap && buf) {
            size_t k = w.o.n < cap - 1 ? w.o.n : cap - 1;
            memcpy(buf, w.o.s, k);
            buf[k] = 0;
        }
    }
    for (uint32_t i = 0; w.vname && i <= w.nv; i++) free(w.vname[i]);
    for (uint32_t i = 0; w.aname && i <= w.na; i++) free(w.aname[i]);
    free(w.vname); free(w.aname);
    free(w.cnt); free(w.lab); free(w.vw); free(w.aw); free(w.vpos); free(w.apos);
    free(w.cix); free(w.recs); free(w.o.s);
    free(copy);
    return rc;
}

/* ------------------------------------------------------------------ */
/* The parser                                                          */
/* ------------------------------------------------------------------ */

enum { T_EOF, T_LP, T_RP, T_LB, T_RB, T_ATOM, T_NAME, T_STR, T_LABDEF, T_LABREF };

typedef struct {
    int         t;
    const char *s;      /* T_ATOM: the atom; T_NAME, T_STR: the text between
                         * the delimiters, still escaped                    */
    size_t      n;
    uint32_t    line, col;
    uint32_t    lab;    /* T_LABDEF, T_LABREF */
} tok_t;

typedef struct {
    const char *p, *e;  /* position, end */
    const char *bol;    /* start of the line */
    uint32_t    line;
    int         head;   /* the next token follows a '(' */
} lex_t;

/* A declaration, read by the first pass. */
typedef struct {
    uint32_t    is_array, id, width, sgn, kind, order, slot, size_random, has_bounds;
    int64_t     lo, hi;
    uint32_t    name_at, name_n;  /* in ps_t.strs */
    uint32_t    line, col;        /* of the name */
} decl_t;

typedef struct {
    dvs_expr_t spec;
    uint32_t   constraint_id, soft, file, line;
    uint32_t   src_at, src_n;     /* src_at UINT32_MAX: none */
} pcons_t;

typedef struct {
    lex_t           L;
    tok_t           tk;           /* the lookahead token, when `have` */
    int             have;
    jmp_buf         jb;
    char           *why;
    size_t          whylen;
    dvs_builder_t  *b;
    sb_t            strs;         /* names, sources, files (unescaped) */
    sb_t            scratch;      /* unescaping */
    char           *namebuf;      /* the names, as pass 1 left strs: the keys */
    htab_t          names;        /* name -> decl index */
    decl_t         *decls;
    uint32_t        n_decls, cap_decls, next_decl;
    uint32_t        n_var_decls, n_array_decls;
    uint32_t       *vw, *aw;      /* widths by id */
    uint32_t        nv, na;       /* id ranges (max id + 1) */
    uint32_t       *vdecl, *adecl;/* decl index by id, UINT32_MAX: none */
    dvs_expr_t     *lab;          /* by label number; EXPR_NULL: undefined */
    uint32_t        n_lab_cap;
    uint32_t       *stk;          /* operands being collected */
    size_t          n_stk, cap_stk;
    pcons_t        *cons;
    uint32_t        n_cons, cap_cons;
    uint32_t       *files;        /* (at, n) pairs in strs */
    uint32_t        n_files, cap_files, site_line;
    void           *entries;      /* dist entries being collected */
    size_t          cap_entries;
} ps_t;

static void _perr_at(ps_t *P, uint32_t line, uint32_t col, const char *fmt, ...) {
    if (P->why && P->whylen) {
        int k = snprintf(P->why, P->whylen, "%u:%u: ", line, col);
        if (k >= 0 && (size_t)k < P->whylen) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(P->why + k, P->whylen - (size_t)k, fmt, ap);
            va_end(ap);
        }
    }
    longjmp(P->jb, 1);
}
#define PERR(P, tok, ...) _perr_at((P), (tok)->line, (tok)->col, __VA_ARGS__)

static void _poom(ps_t *P) {
    _perr_at(P, P->L.line, (uint32_t)(P->L.p - P->L.bol) + 1, "out of memory");
}

static int _is_space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }
static int _is_delim(int c) { return _is_space(c) || c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == ';'; }

static void _lex(ps_t *P, tok_t *t) {
    lex_t *L = &P->L;
    for (;;) {                                   /* blanks and ; comments */
        while (L->p < L->e && _is_space((unsigned char)*L->p)) {
            if (*L->p == '\n') { L->line++; L->bol = L->p + 1; }
            L->p++;
        }
        if (L->p < L->e && *L->p == ';') {
            while (L->p < L->e && *L->p != '\n') L->p++;
            continue;
        }
        break;
    }
    int head = L->head;
    L->head = 0;
    t->line = L->line;
    t->col = (uint32_t)(L->p - L->bol) + 1;
    t->s = L->p;
    t->n = 0;
    if (L->p == L->e) { t->t = T_EOF; return; }
    char c = *L->p;
    if (c == '(') { L->p++; t->t = T_LP; L->head = 1; return; }
    if (c == ')') { L->p++; t->t = T_RP; return; }
    if (head) {                  /* an operator or keyword: anything but blanks and parens */
        while (L->p < L->e && !_is_space((unsigned char)*L->p) && *L->p != '(' && *L->p != ')')
            L->p++;
        t->t = T_ATOM;
        t->n = (size_t)(L->p - t->s);
        return;
    }
    if (c == '[') { L->p++; t->t = T_LB; return; }
    if (c == ']') { L->p++; t->t = T_RB; return; }
    if (c == '"' || c == '|') {
        const char *q = ++L->p;
        while (L->p < L->e && *L->p != c) {
            if (*L->p == '\\' && L->p + 1 < L->e) L->p++;
            else if (*L->p == '\n') break;
            L->p++;
        }
        if (L->p >= L->e || *L->p != c)
            _perr_at(P, t->line, t->col, c == '"' ? "unterminated string" : "unterminated |name|");
        t->t = c == '"' ? T_STR : T_NAME;
        t->s = q;
        t->n = (size_t)(L->p - q);
        L->p++;
        return;
    }
    if (c == '%' && L->p + 1 < L->e && _is_digit((unsigned char)L->p[1])) {
        uint64_t v = 0;
        L->p++;
        while (L->p < L->e && _is_digit((unsigned char)*L->p)) {
            v = v * 10 + (uint64_t)(*L->p - '0');
            if (v > (1u << 26)) _perr_at(P, t->line, t->col, "label number too large");
            L->p++;
        }
        t->lab = (uint32_t)v;
        if (L->p < L->e && *L->p == '=') { L->p++; t->t = T_LABDEF; }
        else t->t = T_LABREF;
        t->n = (size_t)(L->p - t->s);
        return;
    }
    while (L->p < L->e && !_is_delim((unsigned char)*L->p) && *L->p != '|') L->p++;
    t->t = T_ATOM;
    t->n = (size_t)(L->p - t->s);
}

static tok_t *_peek(ps_t *P) {
    if (!P->have) { _lex(P, &P->tk); P->have = 1; }
    return &P->tk;
}
static tok_t _next(ps_t *P) {
    _peek(P);
    P->have = 0;
    return P->tk;
}
static const char *_tname(int t) {
    static const char *const n[] = { "end of text", "'('", "')'", "'['", "']'", "an atom",
                                     "a |name|", "a string", "a label", "a label" };
    return n[t];
}
static tok_t _expect(ps_t *P, int t) {
    tok_t k = _next(P);
    if (k.t != t) PERR(P, &k, "expected %s, found %s", _tname(t), _tname(k.t));
    return k;
}
static int _is(const tok_t *k, const char *s) {
    size_t n = strlen(s);
    return k->t == T_ATOM && k->n == n && !memcmp(k->s, s, n);
}
/* A save point: the lexer and the lookahead. */
typedef struct { lex_t L; tok_t tk; int have; } psave_t;
static psave_t _save(ps_t *P) { psave_t s = { P->L, P->tk, P->have }; return s; }
static void _restore(ps_t *P, const psave_t *s) { P->L = s->L; P->tk = s->tk; P->have = s->have; }

/* Skip one form or atom, without building anything. */
static void _skip(ps_t *P) {
    tok_t k = _next(P);
    while (k.t == T_LABDEF) k = _next(P);
    if (k.t == T_LB || k.t == T_LP) {
        uint32_t depth = 1;
        while (depth) {
            tok_t t = _next(P);
            if (t.t == T_EOF) PERR(P, &t, "unbalanced parentheses");
            if (t.t == T_LP || t.t == T_LB) depth++;
            else if (t.t == T_RP || t.t == T_RB) depth--;
        }
        return;
    }
    if (k.t == T_RP || k.t == T_RB || k.t == T_EOF) PERR(P, &k, "unexpected %s", _tname(k.t));
}

/* Numbers */
static int _parse_u64(const char *s, size_t n, unsigned base, uint64_t *out) {
    uint64_t v = 0;
    size_t digits = 0;
    for (size_t i = 0; i < n; i++) {
        int c = (unsigned char)s[i], d;
        if (c == '_' && digits) continue;
        if (_is_digit(c)) d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        if ((unsigned)d >= base) return -1;
        if (v > (UINT64_MAX - (uint64_t)d) / base) return -1;
        v = v * base + (uint64_t)d;
        digits++;
    }
    if (!digits) return -1;
    *out = v;
    return 0;
}
static uint32_t _u32(ps_t *P, const tok_t *k) {
    uint64_t v;
    if (k->t != T_ATOM || _parse_u64(k->s, k->n, 10, &v) || v > UINT32_MAX)
        PERR(P, k, "expected an unsigned 32-bit number");
    return (uint32_t)v;
}
static uint32_t _next_u32(ps_t *P) { tok_t k = _next(P); return _u32(P, &k); }
static int64_t _i64(ps_t *P, const tok_t *k) {
    uint64_t v;
    int neg = k->t == T_ATOM && k->n && k->s[0] == '-';
    if (k->t != T_ATOM || _parse_u64(k->s + neg, k->n - (size_t)neg, 10, &v)
            || v > (neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX))
        PERR(P, k, "expected a signed 64-bit number");
    return neg ? (int64_t)(0 - v) : (int64_t)v;
}
static int64_t _next_i64(ps_t *P) { tok_t k = _next(P); return _i64(P, &k); }
static int _is_type(const tok_t *k, uint32_t *w, uint32_t *s) {
    uint64_t v;
    if (k->t != T_ATOM || k->n < 2 || (k->s[0] != 'u' && k->s[0] != 's')) return 0;
    for (size_t i = 1; i < k->n; i++) if (!_is_digit((unsigned char)k->s[i])) return 0;
    if (_parse_u64(k->s + 1, k->n - 1, 10, &v) || v == 0 || v > DVS_MAX_WIDTH) return 0;
    *w = (uint32_t)v; *s = k->s[0] == 's';
    return 1;
}
static int _is_number(const tok_t *k) {
    if (k->t != T_ATOM || !k->n) return 0;
    for (size_t i = 0; i < k->n; i++) if (!_is_digit((unsigned char)k->s[i])) return 0;
    return 1;
}

/* Unescape the text of a T_STR or T_NAME token into P->strs; returns its
 * offset there (and its length in *n). */
static uint32_t _unescape(ps_t *P, const tok_t *k, uint32_t *n) {
    size_t at = P->strs.n;
    for (size_t i = 0; i < k->n; i++) {
        char c = k->s[i];
        if (c == '\\') {
            if (++i == k->n) PERR(P, k, "bad escape");
            c = k->s[i];
            if (c == 'n') c = '\n';
            else if (c == 't') c = '\t';
            else if (c == 'r') c = '\r';
            else if (c == 'x') {
                uint64_t v;
                if (i + 2 >= k->n || _parse_u64(k->s + i + 1, 2, 16, &v)) PERR(P, k, "bad \\x escape");
                c = (char)v;
                i += 2;
            } else if (c != '\\' && c != '"' && c != '|') PERR(P, k, "bad escape \\%c", c);
        }
        sb_ch(&P->strs, c);
    }
    sb_ch(&P->strs, 0);                  /* a NUL after each, for the metadata */
    if (P->strs.oom) _poom(P);
    if (P->strs.n >= UINT32_MAX) _poom(P);
    *n = (uint32_t)(P->strs.n - at - 1);
    return (uint32_t)at;
}

/* A name: a plain atom or a |name|. Returns its decl index, or fails. */
static const char *_name_text(ps_t *P, const tok_t *k, size_t *n) {
    if (k->t == T_NAME) {
        size_t mark = P->strs.n;
        uint32_t len, at = _unescape(P, k, &len);
        /* keep it in scratch, not strs: lookups must not grow strs */
        P->scratch.n = 0;
        sb_put(&P->scratch, P->strs.s + at, len);
        if (P->scratch.oom) _poom(P);
        P->strs.n = mark;
        *n = len;
        return P->scratch.s ? P->scratch.s : "";
    }
    if (k->t != T_ATOM || !k->n || _is_digit((unsigned char)k->s[0]) || k->s[0] == '-'
            || k->s[0] == '\'' || k->s[0] == '@')
        PERR(P, k, "expected a name");
    *n = k->n;
    return k->s;
}
static uint32_t _lookup(ps_t *P, const tok_t *k, int array) {
    size_t n;
    const char *s = _name_text(P, k, &n);
    const hent_t *e = ht_get(&P->names, s, n);
    if (!e) PERR(P, k, "%s '%.*s' is not declared", array ? "array" : "variable", (int)n, s);
    const decl_t *d = &P->decls[e->val];
    if ((int)d->is_array != array)
        PERR(P, k, "'%.*s' is %s", (int)n, s, array ? "a variable, not an array" : "an array, not a variable");
    return d->id;
}
static uint32_t _next_var(ps_t *P) { tok_t k = _next(P); return _lookup(P, &k, 0); }
static uint32_t _next_array(ps_t *P) { tok_t k = _next(P); return _lookup(P, &k, 1); }

static void _push(ps_t *P, uint32_t v) {
    if (P->n_stk == P->cap_stk) {
        size_t c = P->cap_stk ? P->cap_stk * 2 : 64;
        uint32_t *s = realloc(P->stk, c * sizeof *s);
        if (!s) _poom(P);
        P->stk = s; P->cap_stk = c;
    }
    P->stk[P->n_stk++] = v;
}

static dvs_expr_t _built(ps_t *P, const tok_t *k, dvs_expr_t r) {
    if (r == EXPR_NULL) PERR(P, k, "the builder refused this expression (or memory ran out)");
    return r;
}

/* The shallow width of a node just built (see _shallow_width). */
static uint32_t _psw(ps_t *P, dvs_expr_t r) {
    const void *n = dvs_builder_ref_ptr(P->b, r);
    return n ? _shallow_width(n, P->vw, P->nv, P->aw, P->na) : 0;
}

/* A literal: N (unsized, signed), 'dN (unsized, unsigned), W'[s](d|h|b|o)N. */
static dvs_expr_t _plit(ps_t *P, const tok_t *k) {
    const char *s = k->s, *q = memchr(s, '\'', k->n);
    if (!q) return _built(P, k, dvs_builder_expr_const(P->b, _i64(P, k), 1));
    uint64_t width = 0;
    if (q > s && (_parse_u64(s, (size_t)(q - s), 10, &width) || width == 0 || width > DVS_MAX_WIDTH))
        PERR(P, k, "bad literal width");
    const char *p = q + 1, *e = s + k->n;
    int sgn = 0;
    if (p < e && *p == 's') { sgn = 1; p++; }
    if (p == e) PERR(P, k, "bad literal");
    unsigned base = *p == 'd' ? 10 : *p == 'h' ? 16 : *p == 'b' ? 2 : *p == 'o' ? 8 : 0;
    if (!base) PERR(P, k, "bad literal base");
    p++;
    int neg = p < e && *p == '-' && base == 10;
    p += neg;
    if (width <= 64) {
        uint64_t v;
        if (_parse_u64(p, (size_t)(e - p), base, &v)) PERR(P, k, "bad literal value");
        if (neg) v = 0 - v;
        if (width == 0) return _built(P, k, dvs_builder_expr_const(P->b, (int64_t)v, (uint8_t)sgn));
        return _built(P, k, dvs_builder_expr_const_sized(P->b, (int64_t)v, (uint8_t)sgn,
                                                         (uint32_t)width));
    }
    if (base != 16 && base != 2) PERR(P, k, "a literal over 64 bits is written in 'h or 'b");
    if (neg) PERR(P, k, "bad literal value");
    uint32_t n_limbs = (uint32_t)((width + 63) / 64);
    uint64_t *limbs = calloc(n_limbs, sizeof *limbs);
    if (!limbs) _poom(P);
    unsigned per = base == 16 ? 4 : 1;
    uint64_t bit = 0;
    size_t digits = 0;
    for (const char *c = e; c-- > p;) {
        int d;
        if (*c == '_') continue;
        if (_is_digit((unsigned char)*c)) d = *c - '0';
        else if (*c >= 'a' && *c <= 'f') d = *c - 'a' + 10;
        else if (*c >= 'A' && *c <= 'F') d = *c - 'A' + 10;
        else d = 99;
        if ((unsigned)d >= base) { free(limbs); PERR(P, k, "bad literal digit"); }
        digits++;
        if (d) {                             /* a digit never straddles two limbs */
            if (bit >= (uint64_t)n_limbs * 64) {
                free(limbs); PERR(P, k, "literal value wider than its width");
            }
            limbs[bit / 64] |= (uint64_t)d << (bit % 64);
        }
        bit += per;
    }
    if (!digits) { free(limbs); PERR(P, k, "bad literal value"); }
    dvs_expr_t r = dvs_builder_expr_const_wide(P->b, n_limbs, limbs, (uint32_t)width, (uint8_t)sgn);
    free(limbs);
    return _built(P, k, r);
}

static dvs_expr_t _pexpr(ps_t *P, uint32_t depth);

/* One operand, then the closing ')' check is the caller's. */
static dvs_expr_t _pkid(ps_t *P, uint32_t depth) { return _pexpr(P, depth + 1); }

static int _binop_of(const tok_t *k) {
    for (int i = 0; i <= DVS_BIN_LSHR; i++) if (_is(k, _binop[i])) return i;
    return -1;
}

/* The operator form after its head `h`; the ')' is consumed here. */
static dvs_expr_t _pform(ps_t *P, const tok_t *h, uint32_t depth) {
    dvs_builder_t *b = P->b;
    dvs_expr_t r;
    int op;
    if (h->t != T_ATOM) PERR(P, h, "expected an operator");
    char c0 = h->n ? h->s[0] : 0;
    if (c0 == '-' && h->n == 1) {
        dvs_expr_t a = _pkid(P, depth);
        if (_peek(P)->t == T_RP)
            r = dvs_builder_expr_unary(b, DVS_UN_NEG, a);
        else {
            dvs_expr_t c = _pkid(P, depth);
            r = dvs_builder_expr_binary(b, DVS_BIN_SUB, a, c);
        }
    } else if (_is(h, "!") || _is(h, "~")) {
        dvs_expr_t a = _pkid(P, depth);
        r = dvs_builder_expr_unary(b, c0 == '!' ? DVS_UN_NOT : DVS_UN_INVERT, a);
    } else if ((op = _binop_of(h)) >= 0) {
        dvs_expr_t a = _pkid(P, depth);
        dvs_expr_t c = _pkid(P, depth);
        r = dvs_builder_expr_binary(b, (dvs_binop_t)op, a, c);
    } else if (_is(h, "?")) {
        dvs_expr_t a = _pkid(P, depth), t = _pkid(P, depth), e = _pkid(P, depth);
        r = dvs_builder_expr_ite(b, a, t, e);
    } else if (_is(h, "range")) {
        dvs_expr_t v = _pkid(P, depth), lo = _pkid(P, depth), hi = _pkid(P, depth);
        r = dvs_builder_expr_in_range(b, v, lo, hi);
    } else if (_is(h, "inside") || _is(h, "sum")) {
        dvs_expr_t v = _pkid(P, depth);
        size_t base = P->n_stk;
        while (_peek(P)->t != T_RP) _push(P, _pkid(P, depth));
        uint32_t n = (uint32_t)(P->n_stk - base);
        r = c0 == 'i' ? dvs_builder_expr_in_set(b, v, n, P->stk + base)
                      : dvs_builder_expr_sum(b, v, n, P->stk + base);
        P->n_stk = base;
    } else if (_is(h, "reach")) {
        /* The int64s go on the stack as two words each, low first. */
        uint32_t L = _next_u32(P), F = _next_u32(P);
        if (L < 2 || F == 0 || (uint64_t)L * F > 0xFFFFFFu)
            PERR(P, h, "reach needs 2 or more layers of 1 or more fields");
        size_t base = P->n_stk;
        _expect(P, T_LB);
        while (_peek(P)->t != T_RB) _push(P, _pkid(P, depth));
        _expect(P, T_RB);
        size_t n_refs = P->n_stk - base;
        if (n_refs != (size_t)L * F + L - 1)
            PERR(P, h, "reach with %u layers of %u fields has %zu refs, not %u", L, F,
                 n_refs, L * F + L - 1);
        size_t sb = P->n_stk;
        _expect(P, T_LB);
        while (_peek(P)->t != T_RB) {
            uint64_t v = (uint64_t)_next_i64(P);
            _push(P, (uint32_t)v); _push(P, (uint32_t)(v >> 32));
        }
        _expect(P, T_RB);
        size_t n_vals = (P->n_stk - sb) / 2;
        if (!n_vals || n_vals % F) PERR(P, h, "reach states are not whole states of %u fields", F);
        size_t eb = P->n_stk;
        _expect(P, T_LB);
        while (_peek(P)->t != T_RB) {
            _push(P, _next_u32(P));
            uint64_t v = (uint64_t)_next_i64(P);
            _push(P, (uint32_t)v); _push(P, (uint32_t)(v >> 32));
            _push(P, _next_u32(P));
        }
        _expect(P, T_RB);
        size_t n_e = (P->n_stk - eb) / 4;
        if (!n_e) PERR(P, h, "reach needs one or more edges");
        int64_t *st = malloc(n_vals * sizeof *st), *lb = malloc(n_e * sizeof *lb);
        uint32_t *fr = malloc(n_e * sizeof *fr), *to = malloc(n_e * sizeof *to);
        r = EXPR_NULL;
        if (st && lb && fr && to) {
            for (size_t i = 0; i < n_vals; i++)
                st[i] = (int64_t)((uint64_t)P->stk[sb + 2 * i]
                                  | (uint64_t)P->stk[sb + 2 * i + 1] << 32);
            for (size_t i = 0; i < n_e; i++) {
                const uint32_t *q = P->stk + eb + 4 * i;
                fr[i] = q[0]; to[i] = q[3];
                lb[i] = (int64_t)((uint64_t)q[1] | (uint64_t)q[2] << 32);
            }
            r = dvs_builder_expr_reach(b, L, F, P->stk + base, P->stk + base + (size_t)L * F,
                                       (uint32_t)(n_vals / F), st, (uint32_t)n_e, fr, lb, to);
        }
        free(st); free(lb); free(fr); free(to);
        P->n_stk = base;
    } else if (_is(h, "ranges")) {
        dvs_expr_t v = _pkid(P, depth);
        size_t base = P->n_stk;
        while (_peek(P)->t != T_RP) {
            _expect(P, T_LB);
            _push(P, _pkid(P, depth));
            _push(P, _pkid(P, depth));
            _expect(P, T_RB);
        }
        uint32_t n = (uint32_t)((P->n_stk - base) / 2);
        for (uint32_t i = 0; i < n; i++) _push(P, P->stk[base + 2 * i]);      /* los */
        for (uint32_t i = 0; i < n; i++) _push(P, P->stk[base + 2 * i + 1]);  /* his */
        r = dvs_builder_expr_in_ranges(b, v, n, P->stk + base + 2 * n, P->stk + base + 3 * n);
        P->n_stk = base;
    } else if (_is(h, "zext") || _is(h, "sext")) {
        /* (zext [FROM] TO e) EXTEND; (zext [FROM] uTO|sTO e) SV_CAST */
        uint8_t sx = c0 == 's';
        uint32_t from = 0, to = 0, w, s, cast = 0, dst = 0, has_from = 0;
        tok_t a = _next(P);
        if (_is_type(&a, &w, &s)) { cast = 1; to = w; dst = (uint8_t)s; }
        else {
            uint32_t n1 = _u32(P, &a);
            psave_t sv = _save(P);
            tok_t t2 = _next(P);
            if (_is_type(&t2, &w, &s)) { cast = 1; has_from = 1; from = n1; to = w; dst = (uint8_t)s; }
            else if (_is_number(&t2) && _peek(P)->t != T_RP) { has_from = 1; from = n1; to = _u32(P, &t2); }
            else { _restore(P, &sv); to = n1; }
        }
        dvs_expr_t e = _pkid(P, depth);
        if (!has_from) {
            from = _psw(P, e);
            if (!from) PERR(P, h, "give the width the operand is extended from: (%.*s FROM TO e)",
                            (int)h->n, h->s);
        }
        r = cast ? dvs_builder_expr_sv_cast(b, e, from, to, sx, (uint8_t)dst)
                 : dvs_builder_expr_extend(b, e, from, to, sx);
    } else if (_is(h, "cast")) {
        uint32_t w, s;
        tok_t a = _next(P);
        if (!_is_type(&a, &w, &s)) PERR(P, &a, "expected a type (u8, s32, ...)");
        dvs_expr_t e = _pkid(P, depth);
        r = dvs_builder_expr_cast(b, e, w, (uint8_t)s);
    } else if (_is(h, "[:]")) {
        dvs_expr_t e = _pkid(P, depth);
        uint32_t hi = _next_u32(P), lo = _next_u32(P);
        r = dvs_builder_expr_extract(b, e, hi, lo);
    } else if (_is(h, "{}")) {
        uint32_t low = 0, has_low = 0;
        psave_t sv = _save(P);
        tok_t a = _next(P);
        if (_is_number(&a)) {
            _skip(P);
            if (_peek(P)->t != T_RP) { has_low = 1; low = _u32(P, &a); }
        }
        _restore(P, &sv);
        if (has_low) _next(P);
        dvs_expr_t hi = _pkid(P, depth), lo = _pkid(P, depth);
        if (!has_low) {
            low = _psw(P, lo);
            if (!low) PERR(P, h, "give the width of the low part: ({} W hi lo)");
        }
        r = dvs_builder_expr_concat(b, hi, lo, low);
    } else if (_is(h, "$countones") || _is(h, "$clog2")) {
        dvs_expr_t res = _pkid(P, depth), e = _pkid(P, depth);
        r = h->n == 10 ? dvs_builder_expr_countones(b, res, e) : dvs_builder_expr_clog2(b, res, e);
    } else if (_is(h, "select")) {
        uint32_t base_var = _next_var(P), n = _next_u32(P);
        dvs_expr_t res = _pkid(P, depth), idx = _pkid(P, depth);
        r = dvs_builder_expr_array_select(b, base_var, n, res, idx);
    } else if (_is(h, ".size")) {
        r = dvs_builder_expr_array_size(b, _next_array(P));
    } else if (_is(h, "idx")) {
        r = dvs_builder_expr_loop_index(b, _next_u32(P));
    } else if (_is(h, "[]")) {
        uint32_t a = _next_array(P);
        dvs_expr_t idx = _pkid(P, depth);
        r = dvs_builder_expr_elem(b, a, idx);
    } else if (c0 == '.') {
        int rop = -1;
        for (uint32_t o = 0; o <= DVS_BIN_BXOR; o++)
            if (_reduce_name(o) && _is(h, _reduce_name(o))) rop = (int)o;
        if (rop < 0) PERR(P, h, "unknown operator '%.*s'", (int)h->n, h->s);
        uint32_t a = _next_array(P), level = _next_u32(P);
        dvs_expr_t body = _pkid(P, depth);
        r = dvs_builder_expr_reduce(b, (dvs_binop_t)rop, a, level, body);
    } else {
        PERR(P, h, "unknown operator '%.*s'", (int)h->n, h->s);
    }
    tok_t c = _next(P);
    if (c.t != T_RP) PERR(P, &c, "expected ')' to close '%.*s'", (int)h->n, h->s);
    return _built(P, h, r);
}

static dvs_expr_t _pexpr(ps_t *P, uint32_t depth) {
    tok_t k = _next(P);
    if (depth > MAX_DEPTH) PERR(P, &k, "expression nested over %u deep", MAX_DEPTH);
    switch (k.t) {
    case T_LABREF:
        if (k.lab >= P->n_lab_cap || P->lab[k.lab] == EXPR_NULL)
            PERR(P, &k, "label %%%u is not defined", k.lab);
        return P->lab[k.lab];
    case T_LABDEF: {
        if (k.lab >= P->n_lab_cap) {
            uint32_t c = P->n_lab_cap ? P->n_lab_cap : 64;
            while (c <= k.lab) c *= 2;
            dvs_expr_t *l = realloc(P->lab, c * sizeof *l);
            if (!l) _poom(P);
            for (uint32_t i = P->n_lab_cap; i < c; i++) l[i] = EXPR_NULL;
            P->lab = l; P->n_lab_cap = c;
        }
        if (P->lab[k.lab] != EXPR_NULL) PERR(P, &k, "label %%%u is defined twice", k.lab);
        dvs_expr_t r = _pexpr(P, depth + 1);
        P->lab[k.lab] = r;
        return r;
    }
    case T_ATOM: {
        char c = k.n ? k.s[0] : 0;
        if (_is_digit((unsigned char)c) || c == '-' || c == '\'') return _plit(P, &k);
        /* fall through: a variable */
    }
    /* fall through */
    case T_NAME:
        return _built(P, &k, dvs_builder_expr_var(P->b, _lookup(P, &k, 0)));
    case T_LP: {
        tok_t h = _next(P);
        return _pform(P, &h, depth);
    }
    default:
        PERR(P, &k, "expected an expression, found %s", _tname(k.t));
    }
    return EXPR_NULL;
}

/* ---------------- declarations (the first pass) ---------------- */

static decl_t *_new_decl(ps_t *P) {
    if (P->n_decls == P->cap_decls) {
        uint32_t c = P->cap_decls ? P->cap_decls * 2 : 32;
        decl_t *d = realloc(P->decls, c * sizeof *d);
        if (!d) _poom(P);
        P->decls = d; P->cap_decls = c;
    }
    decl_t *d = &P->decls[P->n_decls++];
    memset(d, 0, sizeof *d);
    return d;
}

/* (var NAME TYPE attr*) or (array NAME (TYPE | (slot N)) attr*), after the head. */
static void _pdecl(ps_t *P, int array) {
    decl_t *d = _new_decl(P);
    uint32_t ix = P->n_decls - 1;
    d->is_array = (uint32_t)array;
    tok_t nk = _next(P);
    size_t n;
    const char *s = _name_text(P, &nk, &n);
    uint32_t len, at;
    if (nk.t == T_NAME) at = _unescape(P, &nk, &len);
    else {
        at = (uint32_t)P->strs.n; len = (uint32_t)n;
        sb_put(&P->strs, s, n); sb_ch(&P->strs, 0);
        if (P->strs.oom) _poom(P);
    }
    d->name_at = at; d->name_n = len;
    d->line = nk.line; d->col = nk.col;
    d->id = array ? P->n_array_decls : P->n_var_decls;
    d->kind = array ? DVS_VAR_RAND : DVS_VAR_RAND;
    d->slot = DVS_NO_SLOT;
    tok_t tk = _next(P);
    uint32_t w, sg;
    if (array && tk.t == T_LP) {
        tok_t h = _next(P);
        if (!_is(&h, "slot")) PERR(P, &h, "expected a type or (slot N)");
        d->slot = _next_u32(P);
        _expect(P, T_RP);
        d->width = 1; d->kind = DVS_VAR_STATE;
    } else if (_is_type(&tk, &w, &sg)) {
        d->width = w; d->sgn = sg;
    } else {
        PERR(P, &tk, "expected a type (u8, s32, ...)");
    }
    for (;;) {
        tok_t a = _next(P);
        if (a.t == T_RP) break;
        if (a.t == T_LP) {
            tok_t h = _next(P);
            if (_is(&h, "order")) {
                uint32_t o = _next_u32(P);
                if (o > 0xffff) PERR(P, &h, "an order is 16 bits");
                d->order = o;
            } else if (_is(&h, "id")) {
                d->id = _next_u32(P);
            } else if (!array && _is(&h, "bounds")) {
                d->lo = _next_i64(P); d->hi = _next_i64(P); d->has_bounds = 1;
            } else {
                PERR(P, &h, "unknown attribute '%.*s'", (int)h.n, h.s);
            }
            _expect(P, T_RP);
        } else if (_is(&a, "rand")) d->kind = DVS_VAR_RAND;
        else if (!array && _is(&a, "aux")) d->kind = DVS_VAR_AUX;
        else if (!array && _is(&a, "randc")) d->kind = DVS_VAR_RANDC;
        else if (_is(&a, "state")) d->kind = DVS_VAR_STATE;
        else if (array && _is(&a, "size_random")) d->size_random = 1;
        else PERR(P, &a, "unknown attribute");
    }
    if (array) P->n_array_decls++; else P->n_var_decls++;
    (void)ix;
}

/* Pass 1: the declarations, so a name may be used before it is declared. */
static void _pass1(ps_t *P) {
    _expect(P, T_LP);
    tok_t h = _next(P);
    if (!_is(&h, "dvs")) PERR(P, &h, "expected (dvs VERSION ...)");
    tok_t v = _next(P);
    if (_u32(P, &v) != DVS_TEXT_VERSION)
        PERR(P, &v, "text version %.*s, this library reads %u", (int)v.n, v.s, DVS_TEXT_VERSION);
    for (;;) {
        tok_t k = _peek(P)[0];
        if (k.t == T_RP) break;
        if (k.t != T_LP) PERR(P, &k, "expected an item, found %s", _tname(k.t));
        psave_t sv = _save(P);
        _next(P);
        tok_t hd = _next(P);
        if (_is(&hd, "var") || _is(&hd, "array")) {
            _pdecl(P, hd.s[0] == 'a');
        } else {
            _restore(P, &sv);
            _skip(P);
        }
    }
    _next(P);
    tok_t e = _next(P);
    if (e.t != T_EOF) PERR(P, &e, "text after the end of the problem");
    /* the names: strs holds only them so far; pass 2 appends to it */
    P->namebuf = malloc(P->strs.n + 1);
    if (!P->namebuf) _poom(P);
    if (P->strs.n) memcpy(P->namebuf, P->strs.s, P->strs.n);
    for (uint32_t i = 0; i < P->n_decls; i++) {
        const decl_t *d = &P->decls[i];
        int rc = ht_put(&P->names, P->namebuf + d->name_at, d->name_n, i);
        if (rc < 0) _poom(P);
        if (rc > 0) _perr_at(P, d->line, d->col, "'%.*s' is declared twice", (int)d->name_n,
                             P->namebuf + d->name_at);
    }
    /* widths and decls by id */
    for (uint32_t i = 0; i < P->n_decls; i++) {
        decl_t *d = &P->decls[i];
        uint32_t *n = d->is_array ? &P->na : &P->nv;
        if (d->id >= *n) *n = d->id + 1;
    }
    P->vw = calloc(P->nv + 1, sizeof *P->vw);
    P->aw = calloc(P->na + 1, sizeof *P->aw);
    P->vdecl = malloc((P->nv + 1) * sizeof *P->vdecl);
    P->adecl = malloc((P->na + 1) * sizeof *P->adecl);
    if (!P->vw || !P->aw || !P->vdecl || !P->adecl) _poom(P);
    for (uint32_t i = 0; i <= P->nv; i++) P->vdecl[i] = UINT32_MAX;
    for (uint32_t i = 0; i <= P->na; i++) P->adecl[i] = UINT32_MAX;
    for (uint32_t i = 0; i < P->n_decls; i++) {
        decl_t *d = &P->decls[i];
        if (d->is_array) { P->aw[d->id] = d->width; P->adecl[d->id] = i; }
        else { P->vw[d->id] = d->width; P->vdecl[d->id] = i; }
    }
}

/* Pass 2: build a declaration read in pass 1. */
static void _build_decl(ps_t *P, const tok_t *at) {
    if (P->next_decl >= P->n_decls) PERR(P, at, "internal: declarations out of step");
    const decl_t *d = &P->decls[P->next_decl++];
    dvs_builder_t *b = P->b;
    if (d->is_array) {
        int rc = d->slot != DVS_NO_SLOT ? dvs_builder_add_slot_array(b, d->id, d->slot)
               : dvs_builder_add_array(b, d->id, d->width, (uint8_t)d->sgn, (dvs_var_kind_t)d->kind);
        if (!rc && d->order) rc = dvs_builder_set_array_order(b, d->id, (uint16_t)d->order);
        if (!rc && d->size_random) rc = dvs_builder_set_array_size_random(b, d->id);
        if (rc) PERR(P, at, "the builder refused this array");
        return;
    }
    int64_t lo = d->lo, hi = d->hi;
    if (!d->has_bounds) _default_bounds(d->width, (int)d->sgn, &lo, &hi);
    if (dvs_builder_add_var(b, d->id, d->width, (uint8_t)d->sgn, lo, hi) == EXPR_NULL
            || (d->kind != DVS_VAR_RAND && dvs_builder_set_var_kind(b, d->id, (dvs_var_kind_t)d->kind))
            || (d->order && dvs_builder_set_var_order(b, d->id, (uint16_t)d->order)))
        PERR(P, at, "the builder refused this variable");
}

/* ---------------- items (the second pass) ---------------- */

static void _pitems(ps_t *P, uint32_t depth);

/* @LINE or @FILE:LINE, a "source" and (id N) after a constraint. */
static void _pcons(ps_t *P, const tok_t *at, dvs_expr_t root, int soft) {
    uint32_t pri = 0, id = 0, file = 0, line = 0, src_at = UINT32_MAX, src_n = 0;
    for (;;) {
        tok_t a = _next(P);
        if (a.t == T_RP) break;
        if (a.t == T_STR) { src_at = _unescape(P, &a, &src_n); continue; }
        if (a.t == T_ATOM && a.n > 1 && a.s[0] == '@') {
            const char *c = memchr(a.s, ':', a.n);
            uint64_t v;
            if (c) {
                if (_parse_u64(a.s + 1, (size_t)(c - a.s - 1), 10, &v) || v > UINT32_MAX)
                    PERR(P, &a, "bad location");
                file = (uint32_t)v;
                if (_parse_u64(c + 1, (size_t)(a.s + a.n - c - 1), 10, &v) || v > UINT32_MAX)
                    PERR(P, &a, "bad location");
            } else if (_parse_u64(a.s + 1, a.n - 1, 10, &v) || v > UINT32_MAX) {
                PERR(P, &a, "bad location");
            }
            line = (uint32_t)v;
            if (file && file >= P->n_files)
                PERR(P, &a, "file %u is not in the (file ...) table", file);
            continue;
        }
        if (a.t == T_LP) {
            tok_t h = _next(P);
            if (soft && _is(&h, "pri")) pri = _next_u32(P);
            else if (_is(&h, "id")) id = _next_u32(P);
            else PERR(P, &h, "unknown attribute");
            _expect(P, T_RP);
            continue;
        }
        PERR(P, &a, "unexpected %s", _tname(a.t));
    }
    dvs_expr_t spec = soft ? dvs_builder_add_soft_constraint(P->b, root, pri)
                           : dvs_builder_add_constraint(P->b, root);
    if (spec == EXPR_NULL) PERR(P, at, "the builder refused this constraint");
    if (id) dvs_builder_set_constraint_id(P->b, spec, soft, id);
    if (P->n_cons == P->cap_cons) {
        uint32_t c = P->cap_cons ? P->cap_cons * 2 : 32;
        pcons_t *n = realloc(P->cons, c * sizeof *n);
        if (!n) _poom(P);
        P->cons = n; P->cap_cons = c;
    }
    P->cons[P->n_cons++] = (pcons_t){ spec, id, (uint32_t)soft, file, line, src_at, src_n };
}

static void *_entry(ps_t *P, uint32_t i, size_t esz) {
    if ((i + 1) * esz > P->cap_entries) {
        size_t c = P->cap_entries ? P->cap_entries * 2 : 16 * esz;
        while (c < (i + 1) * esz) c *= 2;
        void *e = realloc(P->entries, c);
        if (!e) _poom(P);
        P->entries = e; P->cap_entries = c;
    }
    void *e = (char *)P->entries + i * esz;
    memset(e, 0, esz);
    return e;
}

/* (dist TARGET entry*) / (dist_ex TARGET [(if G)] entry*), after the head;
 * the entries are built into P->entries, which nested parsing never uses. */
static void _pdist(ps_t *P, const tok_t *at, int ex) {
    uint32_t target, is_elem = 0;
    dvs_expr_t index = EXPR_NULL, guard = EXPR_NULL;
    tok_t t = _next(P);
    if (t.t == T_LP) {
        tok_t h = _next(P);
        if (!_is(&h, "[]")) PERR(P, &h, "expected a variable or ([] ARRAY INDEX)");
        target = _next_array(P);
        index = _pexpr(P, 1);
        _expect(P, T_RP);
        is_elem = 1;
    } else {
        target = _lookup(P, &t, 0);
    }
    /* entry expressions are parsed one entry at a time, so collect them on
     * the operand stack and fill the entries at the end */
    size_t base = P->n_stk;
    uint32_t n = 0;
    for (;;) {
        tok_t a = _next(P);
        if (a.t == T_RP) break;
        if (a.t != T_LP) PERR(P, &a, "expected a dist entry");
        tok_t h = _next(P);
        if (ex && n == 0 && guard == EXPR_NULL && _is(&h, "if")) {
            guard = _pexpr(P, 1);
            _expect(P, T_RP);
            continue;
        }
        int per = _is(&h, ":=");
        if (!per && !_is(&h, ":/")) PERR(P, &h, "expected (:= ...) or (:/ ...)");
        tok_t v = *_peek(P);
        if (ex) {
            dvs_expr_t lo, hi;
            if (v.t == T_LB) { _next(P); lo = _pexpr(P, 1); hi = _pexpr(P, 1); _expect(P, T_RB); }
            else lo = hi = _pexpr(P, 1);
            dvs_expr_t wt = _pexpr(P, 1);
            _push(P, lo); _push(P, hi); _push(P, wt); _push(P, (uint32_t)per);
        } else {
            int64_t lo, hi;
            if (v.t == T_LB) { _next(P); lo = _next_i64(P); hi = _next_i64(P); _expect(P, T_RB); }
            else lo = hi = _next_i64(P);
            uint32_t wt = _next_u32(P);
            _push(P, (uint32_t)lo); _push(P, (uint32_t)((uint64_t)lo >> 32));
            _push(P, (uint32_t)hi); _push(P, (uint32_t)((uint64_t)hi >> 32));
            _push(P, wt); _push(P, (uint32_t)per);
        }
        _expect(P, T_RP);
        n++;
    }
    dvs_expr_t r;
    if (ex) {
        for (uint32_t i = 0; i < n; i++) {
            dvs_dist_entry_ex_t *e = _entry(P, i, sizeof *e);
            const uint32_t *s = P->stk + base + 4 * i;
            e->lo = s[0]; e->hi = s[1]; e->weight = s[2]; e->is_per_value = (uint8_t)s[3];
        }
        const dvs_dist_entry_ex_t *es = P->entries;
        r = is_elem ? dvs_builder_add_dist_elem_ex(P->b, target, index, guard, n, es)
                    : dvs_builder_add_dist_ex(P->b, target, guard, n, es);
    } else {
        for (uint32_t i = 0; i < n; i++) {
            dvs_dist_entry_t *e = _entry(P, i, sizeof *e);
            const uint32_t *s = P->stk + base + 6 * i;
            e->lo = (int64_t)((uint64_t)s[0] | (uint64_t)s[1] << 32);
            e->hi = (int64_t)((uint64_t)s[2] | (uint64_t)s[3] << 32);
            e->weight = s[4]; e->is_per_value = (uint8_t)s[5];
        }
        const dvs_dist_entry_t *es = P->entries;
        r = is_elem ? dvs_builder_add_dist_elem(P->b, target, index, n, es)
                    : dvs_builder_add_dist(P->b, target, n, es);
    }
    P->n_stk = base;
    if (r == EXPR_NULL) PERR(P, at, "the builder refused this distribution");
}

/* An import path: (WORD...), WORD a slot number or (idx LEVEL). Pushed on the
 * operand stack; returns how many. */
static uint32_t _ppath(ps_t *P) {
    _expect(P, T_LP);
    uint32_t n = 0;
    for (;;) {
        tok_t a = _next(P);
        if (a.t == T_RP) break;
        if (a.t == T_LP) {
            tok_t h = _next(P);
            if (!_is(&h, "idx")) PERR(P, &h, "expected (idx LEVEL)");
            _push(P, DVS_PATH_LOOP(_next_u32(P)));
            _expect(P, T_RP);
        } else {
            _push(P, _u32(P, &a));
        }
        n++;
    }
    return n;
}

/* A member of (unique ...) or an end of (before ...): (elems ARRAY), or a
 * variable (an id) or, for `node`, an expression. */
static uint32_t _pmember(ps_t *P, int node) {
    tok_t *k = _peek(P);
    if (k->t == T_LP) {
        psave_t sv = _save(P);
        _next(P);
        tok_t h = _next(P);
        if (_is(&h, "elems")) {
            uint32_t a = _next_array(P);
            _expect(P, T_RP);
            return DVS_ARRAY_MEMBER(a);
        }
        _restore(P, &sv);
    }
    if (node) return _pexpr(P, 1);
    return _next_var(P);
}

static void _pitem(ps_t *P, uint32_t depth) {
    tok_t lp = _expect(P, T_LP);
    tok_t h = _next(P);
    dvs_builder_t *b = P->b;
    if (_is(&h, "var") || _is(&h, "array")) {
        if (depth) PERR(P, &h, "a declaration inside a foreach");
        /* built from pass 1; skip the form */
        uint32_t d = 1;
        while (d) {
            tok_t t = _next(P);
            if (t.t == T_LP) d++; else if (t.t == T_RP) d--;
        }
        _build_decl(P, &h);
        return;
    }
    if (_is(&h, "hard") || _is(&h, "soft")) {
        dvs_expr_t root = _pexpr(P, 1);
        _pcons(P, &h, root, h.s[0] == 's');
        return;
    }
    if (_is(&h, "dist") || _is(&h, "dist_ex")) { _pdist(P, &h, h.n == 7); return; }
    if (_is(&h, "foreach")) {
        uint32_t a = _next_array(P), level = _next_u32(P);
        if (depth >= DVS_MAX_LOOP_LEVELS || dvs_builder_foreach_begin(b, a, level))
            PERR(P, &h, "the builder refused this foreach");
        while (_peek(P)->t != T_RP) _pitem(P, depth + 1);
        _next(P);
        if (dvs_builder_foreach_end(b)) PERR(P, &h, "the builder refused this foreach");
        return;
    }
    int rc = 0;
    if (_is(&h, "flags")) {
        while (_peek(P)->t != T_RP) {
            tok_t f = _next(P);
            if (_is(&f, "explicit")) dvs_builder_set_explicit(b);
            else if (_is(&f, "soft-iter")) dvs_builder_set_soft_iter(b);
            else PERR(P, &f, "unknown flag");
        }
    } else if (_is(&h, "slots")) {
        dvs_builder_set_n_slots(b, _next_u32(P));
    } else if (_is(&h, "file")) {
        if (P->n_files || P->site_line) PERR(P, &h, "a second (file ...)");
        while (_peek(P)->t == T_STR) {
            tok_t s = _next(P);
            uint32_t n, at = _unescape(P, &s, &n);
            if (P->n_files == P->cap_files) {
                uint32_t c = P->cap_files ? P->cap_files * 2 : 8;
                uint32_t *f = realloc(P->files, 2 * c * sizeof *f);
                if (!f) _poom(P);
                P->files = f; P->cap_files = c;
            }
            P->files[2 * P->n_files] = at;
            P->files[2 * P->n_files + 1] = n;
            P->n_files++;
        }
        if (_peek(P)->t != T_RP) P->site_line = _next_u32(P);
    } else if (_is(&h, "source") || _is(&h, "unique")) {
        size_t base = P->n_stk;
        int uniq = h.s[0] == 'u';
        while (_peek(P)->t != T_RP) _push(P, uniq ? _pmember(P, 0) : _next_var(P));
        uint32_t n = (uint32_t)(P->n_stk - base);
        dvs_expr_t r = uniq ? dvs_builder_add_all_different(b, n, P->stk + base)
                            : dvs_builder_add_source(b, n, P->stk + base);
        P->n_stk = base;
        rc = r == EXPR_NULL;
    } else if (_is(&h, "before")) {
        uint32_t l = _pmember(P, 1), r = _pmember(P, 1);
        rc = dvs_builder_add_before(b, l, r);
    } else if (_is(&h, "export")) {
        rc = dvs_builder_add_export(b, _next_var(P)) < 0;
    } else if (_is(&h, "export_array")) {
        rc = dvs_builder_add_array_export(b, _next_array(P)) < 0;
    } else if (_is(&h, "import") || _is(&h, "import_array")) {
        int arr = h.n == 12;
        uint32_t id = arr ? _next_array(P) : _next_var(P), ex = _next_u32(P);
        size_t base = P->n_stk;
        uint32_t n = _ppath(P);
        rc = arr ? dvs_builder_add_array_import(b, id, n, P->stk + base, ex)
                 : dvs_builder_add_import(b, id, n, P->stk + base, ex);
        P->n_stk = base;
    } else {
        PERR(P, &h, "unknown item '%.*s'", (int)h.n, h.s);
    }
    if (rc) PERR(P, &h, "the builder refused this item");
    tok_t c = _next(P);
    if (c.t != T_RP) PERR(P, &c, "expected ')' to close the item at %u:%u", lp.line, lp.col);
}

static void _pass2(ps_t *P) {
    _expect(P, T_LP);
    _next(P);                               /* dvs */
    _next(P);                               /* the version */
    while (_peek(P)->t != T_RP) _pitem(P, 0);
}

/* The metadata, in one allocation. */
static dvs_text_meta_t *_pmeta(ps_t *P) {
    size_t sz = sizeof(dvs_text_meta_t) + (size_t)P->n_cons * sizeof(dvs_text_cons_t)
              + ((size_t)P->nv + P->na + P->n_files) * sizeof(char *) + P->strs.n + 1;
    dvs_text_meta_t *m = calloc(1, sz);
    if (!m) return NULL;
    dvs_text_cons_t *cons = (dvs_text_cons_t *)(m + 1);
    const char **vn = (const char **)(cons + P->n_cons);
    const char **an = vn + P->nv;
    const char **fl = an + P->na;
    char *strs = (char *)(fl + P->n_files);
    if (P->strs.n) memcpy(strs, P->strs.s, P->strs.n);
    for (uint32_t i = 0; i < P->n_cons; i++) {
        const pcons_t *c = &P->cons[i];
        cons[i].spec = c->spec;
        cons[i].constraint_id = c->constraint_id;
        cons[i].soft = (uint8_t)c->soft;
        cons[i].file = c->file;
        cons[i].line = c->line;
        cons[i].source = c->src_at == UINT32_MAX ? NULL : strs + c->src_at;
    }
    for (uint32_t i = 0; i < P->n_decls; i++) {
        const decl_t *d = &P->decls[i];
        (d->is_array ? an : vn)[d->id] = strs + d->name_at;
    }
    for (uint32_t i = 0; i < P->n_files; i++) fl[i] = strs + P->files[2 * i];
    m->var_names = P->nv ? vn : NULL;
    m->n_var_names = P->nv;
    m->array_names = P->na ? an : NULL;
    m->n_array_names = P->na;
    m->files = P->n_files ? fl : NULL;
    m->n_files = P->n_files;
    m->line = P->site_line;
    m->cons = P->n_cons ? cons : NULL;
    m->n_cons = P->n_cons;
    return m;
}

static void _pfree(ps_t *P) {
    free(P->strs.s); free(P->scratch.s); free(P->names.t); free(P->decls); free(P->namebuf);
    free(P->vw); free(P->aw); free(P->vdecl); free(P->adecl); free(P->lab);
    free(P->stk); free(P->cons); free(P->files); free(P->entries);
}

dvs_problem_t *dvs_problem_parse_text(dvs_builder_t *b, const char *text, size_t len,
                                      size_t *size, dvs_text_meta_t **meta,
                                      char *why, size_t whylen) {
    if (meta) *meta = NULL;
    if (size) *size = 0;
    if (why && whylen) why[0] = 0;
    if (!b || (!text && len)) {
        if (why && whylen) snprintf(why, whylen, "no builder or no text");
        return NULL;
    }
    dvs_builder_reset(b);
    ps_t *P = calloc(1, sizeof *P);     /* jmp_buf and all: off the stack */
    if (!P) {
        if (why && whylen) snprintf(why, whylen, "out of memory");
        return NULL;
    }
    P->b = b;
    P->why = why;
    P->whylen = whylen;
    P->L = (lex_t){ text ? text : "", (text ? text : "") + len, text ? text : "", 1, 0 };
    dvs_problem_t *p = NULL;
    if (setjmp(P->jb) == 0) {
        _pass1(P);
        P->L = (lex_t){ text, text + len, text, 1, 0 };
        P->have = 0;
        _pass2(P);
        size_t sz = 0;
        p = dvs_builder_finalize(b, &sz);
        if (!p) _poom(P);
        if (meta) {
            *meta = _pmeta(P);
            if (!*meta) {
                dvs_builder_free_problem(b, p, sz);
                p = NULL;
                _poom(P);
            }
        }
        if (size) *size = sz;
    } else {
        p = NULL;
        dvs_builder_reset(b);
    }
    _pfree(P);
    free(P);
    return p;
}

void dvs_text_meta_free(dvs_text_meta_t *meta) { free(meta); }

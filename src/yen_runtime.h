// YEN native runtime.
//
// This C source is embedded in yenc and compiled + linked into every native
// executable it produces. It provides the pieces the generated LLVM IR calls
// into: string helpers, growable arrays and panics. Keep it dependency-free
// (libc + libm only) so linking stays a single `cc` invocation.
#ifndef YEN_RUNTIME_H
#define YEN_RUNTIME_H

static const char* YEN_RUNTIME_SOURCE = R"YENRT(
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <sys/time.h>

/* ---------------------------------------------------------------- panic */

__attribute__((noreturn)) void yen_panic(const char* msg, int64_t line) {
    fflush(stdout);
    if (line > 0) fprintf(stderr, "panic at line %lld: %s\n", (long long)line, msg);
    else fprintf(stderr, "panic: %s\n", msg);
    exit(101);
}

__attribute__((noreturn)) void yen_panic_bounds(int64_t index, int64_t len, int64_t line) {
    char buf[160];
    snprintf(buf, sizeof buf, "index out of bounds: the len is %lld but the index is %lld",
             (long long)len, (long long)index);
    yen_panic(buf, line);
}

static void* yen_xmalloc(size_t n) {
    void* p = malloc(n ? n : 1);
    if (!p) yen_panic("out of memory", 0);
    return p;
}

void* yen_alloc(int64_t n) { return yen_xmalloc((size_t)n); }

/* ------------------------------------------------------ reference counts */

/* Every heap object the program sees (strings, arrays, maps) is preceded by
   a 16-byte header holding its reference count. A negative count marks an
   immortal object (string literals emitted by the compiler). The compiler
   emits retain/release calls; objects are freed when the count reaches 0.
   YEN's types cannot form reference cycles, so nothing leaks. */
typedef struct { int64_t rc; int64_t pad; } YenHdr;

static int64_t yen_live_objects = 0;
static int yen_leakcheck_registered = 0;
/* Set when the first goroutine starts: from then on reference counts are
   updated atomically (single-threaded programs keep plain increments). */
static int yen_threaded = 0;
static inline int yen_mt(void) { return __atomic_load_n(&yen_threaded, __ATOMIC_RELAXED); }

static void yen_leakcheck_report(void) {
    fflush(stdout);
    fprintf(stderr, "yen leak check: %lld live object(s)\n", (long long)yen_live_objects);
}

static void yen_leakcheck_init(void) {
    if (yen_leakcheck_registered) return;
    yen_leakcheck_registered = 1;
    const char* lc = getenv("YEN_LEAKCHECK");
    if (lc && *lc && *lc != '0') atexit(yen_leakcheck_report);
}

/* Small-object pool: blocks of up to 256 bytes are recycled through
   per-thread free lists (one per 16-byte size class), so short-lived strings,
   arrays and objects skip malloc/free. The header's `pad` keeps the class
   (0 = plain malloc). Sanitizer builds use malloc directly so they still see
   every use-after-free. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define YEN_NO_POOL 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define YEN_NO_POOL 1
#endif
#endif
#define YEN_POOL_CLASSES 16
#define YEN_POOL_MAX_FREE 4096
typedef struct YenFreeBlock { struct YenFreeBlock* next; } YenFreeBlock;
static _Thread_local YenFreeBlock* yen_pool_free[YEN_POOL_CLASSES];
static _Thread_local int yen_pool_count[YEN_POOL_CLASSES];

static YenHdr* yen_block_alloc(size_t total) {
#ifndef YEN_NO_POOL
    if (total <= YEN_POOL_CLASSES * 16) {
        int c = (int)((total + 15) / 16) - 1;
        YenFreeBlock* b = yen_pool_free[c];
        YenHdr* h;
        if (b) {
            yen_pool_free[c] = b->next;
            yen_pool_count[c]--;
            h = (YenHdr*)b;
        } else {
            h = (YenHdr*)yen_xmalloc((size_t)(c + 1) * 16);
        }
        h->pad = c + 1;
        return h;
    }
#endif
    YenHdr* h = (YenHdr*)yen_xmalloc(total);
    h->pad = 0;
    return h;
}

static void yen_block_free(YenHdr* h) {
#ifndef YEN_NO_POOL
    int64_t c = (h->pad & 0xffffffff) - 1;
    if (c >= 0 && c < YEN_POOL_CLASSES && yen_pool_count[c] < YEN_POOL_MAX_FREE) {
        YenFreeBlock* b = (YenFreeBlock*)h;
        b->next = yen_pool_free[c];
        yen_pool_free[c] = b;
        yen_pool_count[c]++;
        return;
    }
#endif
    free(h);
}

static void* yen_rc_alloc(size_t n) {
    yen_leakcheck_init();
    YenHdr* h = yen_block_alloc(sizeof(YenHdr) + n);
    h->rc = 1;
    if (yen_mt()) __atomic_fetch_add(&yen_live_objects, 1, __ATOMIC_RELAXED);
    else yen_live_objects++;
    return h + 1;
}

static YenHdr* yen_hdr(const void* p) { return (YenHdr*)p - 1; }

void yen_retain(void* p) {
    if (!p) return;
    int64_t* rc = &yen_hdr(p)->rc;
    if (yen_mt()) {
        if (__atomic_load_n(rc, __ATOMIC_RELAXED) >= 0) __atomic_fetch_add(rc, 1, __ATOMIC_RELAXED);
    } else if (*rc >= 0) {
        (*rc)++;
    }
}

/* Decrements; returns 1 when the object must be destroyed by the caller. */
static int yen_rc_dec(void* p) {
    if (!p) return 0;
    int64_t* rc = &yen_hdr(p)->rc;
    if (yen_mt()) {
        if (__atomic_load_n(rc, __ATOMIC_RELAXED) < 0) return 0;  /* immortal */
        return __atomic_sub_fetch(rc, 1, __ATOMIC_ACQ_REL) == 0;
    }
    if (*rc < 0) return 0;
    return --*rc == 0;
}

static void yen_rc_free(void* p) {
    if (yen_mt()) __atomic_fetch_sub(&yen_live_objects, 1, __ATOMIC_RELAXED);
    else yen_live_objects--;
    yen_block_free(yen_hdr(p));
}

void yen_release_str(char* s) {
    if (yen_rc_dec(s)) yen_rc_free(s);
}

int64_t yen_live_count(void) { return yen_live_objects; }

/* Function values (fn(...) -> T): a refcounted box { thunk, drop, captures }.
   On the last release, drop() releases the captured values. */
void yen_fn_release(void* box) {
    if (!yen_rc_dec(box)) return;
    void (*drop)(void*) = ((void (**)(void*))box)[1];
    if (drop) drop(box);
    yen_rc_free(box);
}

/* Generic refcounted blocks (trait objects): allocate, drop a reference,
   free the block once the payload has been released. */
void* yen_obj_alloc(int64_t n) { return yen_rc_alloc((size_t)n); }
int8_t yen_dec_ref(void* p) { return (int8_t)yen_rc_dec(p); }
void yen_free_ref(void* p) { yen_rc_free(p); }

/* -------------------------------------------------------------- strings */

static char* yen_str_alloc(size_t n) {  /* n chars + NUL, refcounted */
    return (char*)yen_rc_alloc(n + 1);
}

static char* yen_strndup(const char* s, size_t n) {
    char* r = yen_str_alloc(n);
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

char* yen_str_concat(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    char* r = yen_str_alloc(la + lb);
    memcpy(r, a, la);
    memcpy(r + la, b, lb + 1);
    return r;
}

int64_t yen_str_len(const char* s) { return (int64_t)strlen(s); }
int64_t yen_str_cmp(const char* a, const char* b) { return (int64_t)strcmp(a, b); }

char* yen_i64_to_str(int64_t v) {  /* no printf: this is on hot paths (str(i)) */
    char buf[24];
    char* p = buf + sizeof buf;
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do { *--p = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) *--p = '-';
    return yen_strndup(p, (size_t)(buf + sizeof buf - p));
}

/* Formats v into buf (at least 24 bytes); returns the start of the digits. */
char* yen_i64_fmt(int64_t v, char* buf) {
    char* p = buf + 23;
    *p = 0;
    uint64_t u = v < 0 ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do { *--p = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) *--p = '-';
    return p;
}

/* a + b + c + ... in one allocation */
char* yen_str_concat_n(const char** parts, int64_t n) {
    size_t total = 0;
    size_t lens[64];
    for (int64_t i = 0; i < n; ++i) {
        size_t l = strlen(parts[i]);
        if (i < 64) lens[i] = l;
        total += l;
    }
    char* r = yen_str_alloc(total);
    char* w = r;
    for (int64_t i = 0; i < n; ++i) {
        size_t l = i < 64 ? lens[i] : strlen(parts[i]);
        memcpy(w, parts[i], l);
        w += l;
    }
    *w = 0;
    return r;
}

char* yen_u64_to_str(uint64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%llu", (unsigned long long)v);
    return yen_strndup(buf, (size_t)n);
}

/* Same formatting as the interpreter: fixed notation, trailing zeros
   trimmed but at least one digit after the dot (3.0, 2.5, 0.125). */
char* yen_f64_to_str(double v) {
    char buf[512];
    if (isnan(v)) return yen_strndup("nan", 3);
    if (isinf(v)) return v > 0 ? yen_strndup("inf", 3) : yen_strndup("-inf", 4);
    int n = snprintf(buf, sizeof buf, "%f", v);
    char* dot = strchr(buf, '.');
    if (dot) {
        char* end = buf + n - 1;
        while (end > dot + 1 && *end == '0') { *end-- = 0; }
        n = (int)(end - buf + 1);
    }
    return yen_strndup(buf, (size_t)n);
}

char* yen_bool_to_str(int8_t b) { return b ? yen_strndup("true", 4) : yen_strndup("false", 5); }

char* yen_str_char_at(const char* s, int64_t i, int64_t line) {
    int64_t len = (int64_t)strlen(s);
    if (i < 0) i += len;
    if (i < 0 || i >= len) yen_panic_bounds(i, len, line);
    return yen_strndup(s + i, 1);
}

char* yen_str_slice(const char* s, int64_t start, int64_t end, int8_t hasEnd) {
    int64_t len = (int64_t)strlen(s);
    if (!hasEnd) end = len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (start >= end) return yen_strndup("", 0);
    return yen_strndup(s + start, (size_t)(end - start));
}

char* yen_str_upper(const char* s) {
    size_t n = strlen(s);
    char* r = yen_strndup(s, n);
    for (size_t i = 0; i < n; i++) r[i] = (char)toupper((unsigned char)r[i]);
    return r;
}

char* yen_str_lower(const char* s) {
    size_t n = strlen(s);
    char* r = yen_strndup(s, n);
    for (size_t i = 0; i < n; i++) r[i] = (char)tolower((unsigned char)r[i]);
    return r;
}

char* yen_str_trim(const char* s) {
    const char* b = s;
    while (*b && isspace((unsigned char)*b)) b++;
    const char* e = s + strlen(s);
    while (e > b && isspace((unsigned char)e[-1])) e--;
    return yen_strndup(b, (size_t)(e - b));
}

int8_t yen_str_contains(const char* s, const char* sub) { return strstr(s, sub) != NULL; }

int8_t yen_str_starts_with(const char* s, const char* p) {
    return strncmp(s, p, strlen(p)) == 0;
}

int8_t yen_str_ends_with(const char* s, const char* p) {
    size_t ls = strlen(s), lp = strlen(p);
    return lp <= ls && memcmp(s + ls - lp, p, lp) == 0;
}

int64_t yen_str_find(const char* s, const char* sub) {
    const char* p = strstr(s, sub);
    return p ? (int64_t)(p - s) : -1;
}

char* yen_str_replace(const char* s, const char* from, const char* to) {
    size_t lf = strlen(from);
    if (lf == 0) return yen_strndup(s, strlen(s));
    size_t lt = strlen(to), count = 0;
    for (const char* p = strstr(s, from); p; p = strstr(p + lf, from)) count++;
    size_t ls = strlen(s);
    char* r = yen_str_alloc(ls + count * lt - count * lf);
    char* w = r;
    const char* p = s;
    for (const char* q = strstr(p, from); q; q = strstr(p, from)) {
        memcpy(w, p, (size_t)(q - p)); w += q - p;
        memcpy(w, to, lt); w += lt;
        p = q + lf;
    }
    strcpy(w, p);
    return r;
}

char* yen_str_repeat(const char* s, int64_t n) {
    size_t ls = strlen(s);
    if (n <= 0) return yen_strndup("", 0);
    char* r = yen_str_alloc(ls * (size_t)n);
    for (int64_t i = 0; i < n; i++) memcpy(r + ls * (size_t)i, s, ls);
    r[ls * (size_t)n] = 0;
    return r;
}

int64_t yen_str_to_i64(const char* s, int64_t line) {
    char* end;
    while (isspace((unsigned char)*s)) s++;
    long long v = strtoll(s, &end, 10);
    if (end == s) {
        char buf[256];
        snprintf(buf, sizeof buf, "cannot convert string '%.200s' to int", s);
        yen_panic(buf, line);
    }
    return (int64_t)v;
}

double yen_str_to_f64(const char* s, int64_t line) {
    char* end;
    double v = strtod(s, &end);
    if (end == s) {
        char buf[256];
        snprintf(buf, sizeof buf, "cannot convert string '%.200s' to float", s);
        yen_panic(buf, line);
    }
    return v;
}

/* ------------------------------------------------------------ borrows */

/* While a method runs with `this` pointing into an array element or a map
   value, the container is borrowed (a count in the header's high bits).
   Changing its size or freeing it then would leave `this` dangling, so it
   panics instead, like Rust's RefCell. */
#define YEN_BORROW_UNIT ((int64_t)1 << 32)
static _Thread_local int64_t yen_borrow_line;
void yen_borrow(void* c, int64_t line) {
    ((YenHdr*)c - 1)->pad += YEN_BORROW_UNIT;
    yen_borrow_line = line;
}
void yen_unborrow(void* c) { ((YenHdr*)c - 1)->pad -= YEN_BORROW_UNIT; }
static void yen_check_unborrowed(void* c, const char* what) {
    if (((YenHdr*)c - 1)->pad >= YEN_BORROW_UNIT) {
        char buf[240];
        snprintf(buf, sizeof buf,
                 "%s while the method called at line %lld runs on one of its elements (`this` would dangle)",
                 what, (long long)yen_borrow_line);
        yen_panic(buf, 0);
    }
}
void yen_check_map_unborrowed(void* m) { yen_check_unborrowed(m, "a map lost a key"); }

/* --------------------------------------------------------------- arrays */

typedef struct {
    char* data;
    int64_t len;
    int64_t cap;
} YenArray;

typedef void (*YenSlotFn)(void* slot);

/* Small arrays keep their elements in the same block as the header (one
   allocation); they move to their own buffer when they grow. */
#define YEN_INLINE_ARRAY_BYTES 128
static int yen_array_inline(const YenArray* a) { return a->data == (char*)(a + 1); }

YenArray* yen_array_new(int64_t elemSize, int64_t cap) {
    if (cap < 4) cap = 4;
    size_t bytes = (size_t)(elemSize * cap);
    YenArray* a;
    if (bytes <= YEN_INLINE_ARRAY_BYTES) {
        a = (YenArray*)yen_rc_alloc(sizeof(YenArray) + bytes);
        a->data = (char*)(a + 1);
    } else {
        a = (YenArray*)yen_rc_alloc(sizeof(YenArray));
        a->data = (char*)yen_xmalloc(bytes);
    }
    a->len = 0;
    a->cap = cap;
    return a;
}

/* Drops one reference; on the last one, drops every element and frees. */
void yen_array_release(YenArray* a, int64_t elemSize, YenSlotFn drop) {
    if (!yen_rc_dec(a)) return;
    yen_check_unborrowed(a, "an array was freed");
    if (drop)
        for (int64_t i = 0; i < a->len; i++) drop(a->data + i * elemSize);
    if (!yen_array_inline(a)) free(a->data);
    yen_rc_free(a);
}

/* Reserves one slot at the end and returns its address. */
void* yen_array_push_slot(YenArray* a, int64_t elemSize) {
    yen_check_unborrowed(a, "an array grew");
    if (a->len == a->cap) {
        int64_t ncap = a->cap * 2;
        char* nd;
        if (yen_array_inline(a)) {
            nd = (char*)malloc((size_t)(elemSize * ncap));
            if (nd) memcpy(nd, a->data, (size_t)(elemSize * a->len));
        } else {
            nd = (char*)realloc(a->data, (size_t)(elemSize * ncap));
        }
        if (!nd) yen_panic("out of memory", 0);
        a->data = nd;
        a->cap = ncap;
    }
    return a->data + elemSize * a->len++;
}

/* Removes the last slot and returns its address (valid until the next push). */
void* yen_array_pop_slot(YenArray* a, int64_t elemSize, int64_t line) {
    if (a->len == 0) yen_panic("pop() on an empty array", line);
    yen_check_unborrowed(a, "an array shrank");
    a->len--;
    return a->data + elemSize * a->len;
}

YenArray* yen_array_slice(YenArray* a, int64_t elemSize, int64_t start, int64_t end, int8_t hasEnd,
                          YenSlotFn retain) {
    int64_t len = a->len;
    if (!hasEnd) end = len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    int64_t n = end > start ? end - start : 0;
    YenArray* r = yen_array_new(elemSize, n);
    if (n) memcpy(r->data, a->data + start * elemSize, (size_t)(n * elemSize));
    r->len = n;
    if (retain)
        for (int64_t i = 0; i < n; i++) retain(r->data + i * elemSize);
    return r;
}

void yen_array_reverse(YenArray* a, int64_t elemSize) {
    char tmp[256];
    char* t = elemSize <= (int64_t)sizeof tmp ? tmp : (char*)yen_xmalloc((size_t)elemSize);
    for (int64_t i = 0, j = a->len - 1; i < j; i++, j--) {
        memcpy(t, a->data + i * elemSize, (size_t)elemSize);
        memcpy(a->data + i * elemSize, a->data + j * elemSize, (size_t)elemSize);
        memcpy(a->data + j * elemSize, t, (size_t)elemSize);
    }
    if (t != tmp) free(t);
}

static int yen_cmp_i64(const void* x, const void* y) {
    int64_t a = *(const int64_t*)x, b = *(const int64_t*)y;
    return (a > b) - (a < b);
}
static int yen_cmp_f64(const void* x, const void* y) {
    double a = *(const double*)x, b = *(const double*)y;
    return (a > b) - (a < b);
}
static int yen_cmp_str(const void* x, const void* y) {
    return strcmp(*(const char* const*)x, *(const char* const*)y);
}

void yen_array_sort_i64(YenArray* a) { qsort(a->data, (size_t)a->len, 8, yen_cmp_i64); }
void yen_array_sort_f64(YenArray* a) { qsort(a->data, (size_t)a->len, 8, yen_cmp_f64); }
void yen_array_sort_str(YenArray* a) { qsort(a->data, (size_t)a->len, sizeof(char*), yen_cmp_str); }

YenArray* yen_str_split(const char* s, const char* sep) {
    YenArray* r = yen_array_new(sizeof(char*), 4);
    size_t ls = strlen(sep);
    if (ls == 0) {
        for (const char* p = s; *p; p++) *(char**)yen_array_push_slot(r, sizeof(char*)) = yen_strndup(p, 1);
        return r;
    }
    const char* p = s;
    for (const char* q = strstr(p, sep); q; q = strstr(p, sep)) {
        *(char**)yen_array_push_slot(r, sizeof(char*)) = yen_strndup(p, (size_t)(q - p));
        p = q + ls;
    }
    *(char**)yen_array_push_slot(r, sizeof(char*)) = yen_strndup(p, strlen(p));
    return r;
}

char* yen_str_join(YenArray* parts, const char* sep) {
    size_t ls = strlen(sep), total = 1;
    char** items = (char**)parts->data;
    for (int64_t i = 0; i < parts->len; i++) total += strlen(items[i]) + (i ? ls : 0);
    char* r = yen_str_alloc(total - 1);
    char* w = r;
    for (int64_t i = 0; i < parts->len; i++) {
        if (i) { memcpy(w, sep, ls); w += ls; }
        size_t n = strlen(items[i]);
        memcpy(w, items[i], n); w += n;
    }
    *w = 0;
    return r;
}

/* ----------------------------------------------------------- sort_by */

/* Stable merge sort of `a` (element size esz) by a parallel keys array.
   kind: 0 = int64 keys, 1 = double keys, 2 = string keys. Sorts in place. */
static int yen_key_less(const char* k, int64_t i, int64_t j, int kind) {
    if (kind == 0) return ((const int64_t*)k)[i] < ((const int64_t*)k)[j];
    if (kind == 1) return ((const double*)k)[i] < ((const double*)k)[j];
    return strcmp(((char* const*)k)[i], ((char* const*)k)[j]) < 0;
}

void yen_sort_by_keys(YenArray* a, int64_t esz, YenArray* keys, int64_t kind) {
    int64_t n = a->len;
    if (n < 2) return;
    int64_t* idx = (int64_t*)yen_xmalloc((size_t)n * 8);
    int64_t* tmp = (int64_t*)yen_xmalloc((size_t)n * 8);
    for (int64_t i = 0; i < n; i++) idx[i] = i;
    for (int64_t width = 1; width < n; width *= 2) {
        for (int64_t lo = 0; lo < n; lo += 2 * width) {
            int64_t mid = lo + width < n ? lo + width : n;
            int64_t hi = lo + 2 * width < n ? lo + 2 * width : n;
            int64_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi)
                tmp[k++] = yen_key_less(keys->data, idx[j], idx[i], (int)kind) ? idx[j++] : idx[i++];
            while (i < mid) tmp[k++] = idx[i++];
            while (j < hi) tmp[k++] = idx[j++];
        }
        int64_t* t = idx; idx = tmp; tmp = t;
    }
    char* sorted = (char*)yen_xmalloc((size_t)(n * esz));
    for (int64_t i = 0; i < n; i++) memcpy(sorted + i * esz, a->data + idx[i] * esz, (size_t)esz);
    if (!yen_array_inline(a)) free(a->data);
    a->data = sorted;
    a->cap = n;
    free(idx);
    free(tmp);
}

YenArray* yen_array_concat(YenArray* a, YenArray* b, int64_t esz, YenSlotFn retain) {
    YenArray* r = yen_array_new(esz, a->len + b->len);
    memcpy(r->data, a->data, (size_t)(a->len * esz));
    memcpy(r->data + a->len * esz, b->data, (size_t)(b->len * esz));
    r->len = a->len + b->len;
    if (retain)
        for (int64_t i = 0; i < r->len; i++) retain(r->data + i * esz);
    return r;
}

/* Appends a copy of every element of b to a (b may be a itself). */
void yen_array_extend(YenArray* a, YenArray* b, int64_t esz, YenSlotFn retain) {
    int64_t n = b->len;
    for (int64_t i = 0; i < n; i++) {
        void* slot = yen_array_push_slot(a, esz);
        memcpy(slot, b->data + i * esz, (size_t)esz);
        if (retain) retain(slot);
    }
}

/* ---------------------------------------------------------------- maps */

/* String-keyed hash map with insertion-ordered entries. Values are stored
   inline (vsize bytes each). Removed entries become tombstones and are
   compacted on the next rehash. */
typedef struct {
    char** keys;
    char* vals;
    int8_t* live;
    int64_t count;    /* entries used (live + dead) */
    int64_t cap;      /* entry capacity */
    int64_t size;     /* live entries */
    int64_t* index;   /* open addressing: entry+1, 0 = empty, -1 = deleted */
    int64_t icap;
    int64_t vsize;
} YenMap;

static uint64_t yen_hash(const char* s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ULL; }
    return h;
}

YenMap* yen_map_new(int64_t vsize) {
    YenMap* m = (YenMap*)yen_rc_alloc(sizeof(YenMap));
    m->cap = 8;
    m->keys = (char**)yen_xmalloc(sizeof(char*) * 8);
    m->vals = (char*)yen_xmalloc((size_t)(vsize * 8));
    m->live = (int8_t*)yen_xmalloc(8);
    m->count = m->size = 0;
    m->icap = 16;
    m->index = (int64_t*)calloc(16, sizeof(int64_t));
    m->vsize = vsize;
    return m;
}

static int64_t yen_map_find(YenMap* m, const char* k) {  /* returns index slot */
    uint64_t mask = (uint64_t)m->icap - 1, i = yen_hash(k) & mask;
    int64_t firstDeleted = -1;
    for (;;) {
        int64_t e = m->index[i];
        if (e == 0) return firstDeleted >= 0 ? firstDeleted : (int64_t)i;
        if (e == -1) { if (firstDeleted < 0) firstDeleted = (int64_t)i; }
        else if (strcmp(m->keys[e - 1], k) == 0) return (int64_t)i;
        i = (i + 1) & mask;
    }
}

static void yen_map_rehash(YenMap* m) {
    /* compact live entries, then rebuild the index */
    int64_t w = 0;
    for (int64_t r = 0; r < m->count; r++) {
        if (!m->live[r]) continue;
        m->keys[w] = m->keys[r];
        memmove(m->vals + w * m->vsize, m->vals + r * m->vsize, (size_t)m->vsize);
        m->live[w] = 1;
        w++;
    }
    m->count = w;
    while (m->icap < (w + 1) * 3) m->icap *= 2;
    free(m->index);
    m->index = (int64_t*)calloc((size_t)m->icap, sizeof(int64_t));
    uint64_t mask = (uint64_t)m->icap - 1;
    for (int64_t e = 0; e < w; e++) {
        uint64_t i = yen_hash(m->keys[e]) & mask;
        while (m->index[i]) i = (i + 1) & mask;
        m->index[i] = e + 1;
    }
}

void* yen_map_get(YenMap* m, const char* k) {
    int64_t e = m->index[yen_map_find(m, k)];
    return e > 0 ? m->vals + (e - 1) * m->vsize : NULL;
}

void* yen_map_get_or_panic(YenMap* m, const char* k, int64_t line) {
    void* p = yen_map_get(m, k);
    if (!p) {
        char buf[300];
        snprintf(buf, sizeof buf, "key not found: \"%.250s\"", k);
        yen_panic(buf, line);
    }
    return p;
}

/* Returns the value slot for k, inserting a zeroed one if missing. */
void* yen_map_put_slot(YenMap* m, const char* k) {
    int64_t slot = yen_map_find(m, k);
    int64_t e = m->index[slot];
    if (e > 0) return m->vals + (e - 1) * m->vsize;
    yen_check_unborrowed(m, "a map gained a key");
    if (m->count == m->cap) {
        m->cap *= 2;
        m->keys = (char**)realloc(m->keys, sizeof(char*) * (size_t)m->cap);
        m->vals = (char*)realloc(m->vals, (size_t)(m->vsize * m->cap));
        m->live = (int8_t*)realloc(m->live, (size_t)m->cap);
        if (!m->keys || !m->vals || !m->live) yen_panic("out of memory", 0);
    }
    int64_t n = m->count++;
    m->keys[n] = yen_strndup(k, strlen(k));
    memset(m->vals + n * m->vsize, 0, (size_t)m->vsize);
    m->live[n] = 1;
    m->index[slot] = n + 1;
    m->size++;
    void* result = m->vals + n * m->vsize;
    if (m->count * 2 >= m->icap) {
        yen_map_rehash(m);
        return yen_map_get(m, k);
    }
    return result;
}

int8_t yen_map_remove(YenMap* m, const char* k) {
    int64_t slot = yen_map_find(m, k);
    int64_t e = m->index[slot];
    if (e <= 0) return 0;
    m->live[e - 1] = 0;
    yen_release_str(m->keys[e - 1]);
    m->index[slot] = -1;
    m->size--;
    return 1;
}

int64_t yen_map_len(YenMap* m) { return m->size; }

YenArray* yen_map_keys(YenMap* m) {
    YenArray* r = yen_array_new(sizeof(char*), m->size);
    for (int64_t e = 0; e < m->count; e++)
        if (m->live[e]) {
            yen_retain(m->keys[e]);
            *(char**)yen_array_push_slot(r, sizeof(char*)) = m->keys[e];
        }
    return r;
}

YenArray* yen_map_values(YenMap* m, YenSlotFn retain) {
    YenArray* r = yen_array_new(m->vsize, m->size);
    for (int64_t e = 0; e < m->count; e++)
        if (m->live[e]) {
            void* slot = yen_array_push_slot(r, m->vsize);
            memcpy(slot, m->vals + e * m->vsize, (size_t)m->vsize);
            if (retain) retain(slot);
        }
    return r;
}

void yen_map_release(YenMap* m, YenSlotFn drop) {
    if (!yen_rc_dec(m)) return;
    yen_check_unborrowed(m, "a map was freed");
    for (int64_t e = 0; e < m->count; e++) {
        if (!m->live[e]) continue;
        yen_release_str(m->keys[e]);
        if (drop) drop(m->vals + e * m->vsize);
    }
    free(m->keys);
    free(m->vals);
    free(m->live);
    free(m->index);
    yen_rc_free(m);
}

/* ------------------------------------------------------------- objects */

/* Class instances: refcounted blocks whose first two words are the class id
   and the class's drop function (releases the fields of the real class). */
typedef void (*YenDropFn)(void* obj);

void* yen_obj_new(int64_t size, int64_t classId, YenDropFn drop) {
    void* o = yen_rc_alloc((size_t)size);
    memset(o, 0, (size_t)size);
    ((int64_t*)o)[0] = classId;
    ((YenDropFn*)o)[1] = drop;
    return o;
}

void yen_obj_release(void* o) {
    if (!yen_rc_dec(o)) return;
    YenDropFn drop = ((YenDropFn*)o)[1];
    if (drop) drop(o);
    yen_rc_free(o);
}

/* ------------------------------------------------------------- misc / io */

void yen_print(const char* s) { fputs(s, stdout); fputc('\n', stdout); }

double yen_time_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

double yen_clock(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int64_t yen_ipow(int64_t base, int64_t exp) {
    if (exp < 0) return 0;
    int64_t r = 1;
    while (exp) {
        if (exp & 1) r *= base;
        base *= base;
        exp >>= 1;
    }
    return r;
}

double yen_random(void) {
    static int seeded = 0;
    if (!seeded) { srand((unsigned)time(NULL)); seeded = 1; }
    return (double)rand() / ((double)RAND_MAX + 1.0);
}

char* yen_read_line(const char* prompt) {
    if (prompt && *prompt) { fputs(prompt, stdout); fputc(' ', stdout); fflush(stdout); }
    size_t cap = 128, n = 0;
    char* buf = (char*)yen_xmalloc(cap);
    int c;
    while ((c = fgetc(stdin)) != EOF && c != '\n') {
        if (n + 1 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
        buf[n++] = (char)c;
    }
    buf[n] = 0;
    char* r = yen_strndup(buf, n);
    free(buf);
    return r;
}

/* Copies a C string (e.g. returned by an extern function) into a YEN string. */
char* yen_str_from_c(const char* s) {
    return s ? yen_strndup(s, strlen(s)) : yen_strndup("", 0);
}

char* yen_read_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return yen_strndup("", 0);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* r = yen_str_alloc((size_t)n);
    size_t got = fread(r, 1, (size_t)n, f);
    r[got] = 0;
    fclose(f);
    return r;
}

int8_t yen_write_file(const char* path, const char* data, int8_t append) {
    FILE* f = fopen(path, append ? "ab" : "wb");
    if (!f) return 0;
    size_t n = strlen(data);
    int8_t ok = fwrite(data, 1, n, f) == n;
    fclose(f);
    return ok;
}

/* ---- concurrency: goroutines and channels ----
 * `go f(x)` runs f on a new detached thread. A channel is a refcounted,
 * mutex-protected ring buffer of fixed-size slots; values are moved in on
 * send and out on receive. Capacity 0 is a rendezvous: `send` waits until a
 * receiver has taken the value. */
#include <pthread.h>
#include <unistd.h>

typedef struct { void (*fn)(void*); void* env; } YenGoStart;
static int64_t yen_goroutines = 0;
static pthread_mutex_t yen_go_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t yen_go_cv = PTHREAD_COND_INITIALIZER;

static void* yen_go_main(void* p) {
    YenGoStart st = *(YenGoStart*)p;
    free(p);
    st.fn(st.env);
    pthread_mutex_lock(&yen_go_mtx);
    yen_goroutines--;
    pthread_cond_broadcast(&yen_go_cv);
    pthread_mutex_unlock(&yen_go_mtx);
    return NULL;
}

void yen_go(void (*fn)(void*), void* env) {
    __atomic_store_n(&yen_threaded, 1, __ATOMIC_RELAXED);
    YenGoStart* st = (YenGoStart*)yen_xmalloc(sizeof *st);
    st->fn = fn;
    st->env = env;
    pthread_mutex_lock(&yen_go_mtx);
    yen_goroutines++;
    pthread_mutex_unlock(&yen_go_mtx);
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 8u << 20);
    if (pthread_create(&t, &attr, yen_go_main, st) != 0) yen_panic("cannot start goroutine", 0);
    pthread_attr_destroy(&attr);
}

/* Shared state between goroutines: an atomic integer and a mutex, both
   reference-counted heap objects. */
typedef struct { int64_t v; } YenAtomic;
YenAtomic* yen_atomic_new(int64_t v) { YenAtomic* a = (YenAtomic*)yen_rc_alloc(sizeof(YenAtomic)); a->v = v; return a; }
int64_t yen_atomic_add(YenAtomic* a, int64_t d) { return __atomic_add_fetch(&a->v, d, __ATOMIC_SEQ_CST); }
int64_t yen_atomic_get(YenAtomic* a) { return __atomic_load_n(&a->v, __ATOMIC_SEQ_CST); }
void yen_atomic_set(YenAtomic* a, int64_t v) { __atomic_store_n(&a->v, v, __ATOMIC_SEQ_CST); }
int8_t yen_atomic_cas(YenAtomic* a, int64_t expected, int64_t desired) {
    return __atomic_compare_exchange_n(&a->v, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
void yen_atomic_release(YenAtomic* a) { if (yen_rc_dec(a)) yen_rc_free(a); }

typedef struct { pthread_mutex_t m; } YenMutex;
YenMutex* yen_mutex_new(void) { YenMutex* m = (YenMutex*)yen_rc_alloc(sizeof(YenMutex)); pthread_mutex_init(&m->m, NULL); return m; }
void yen_mutex_lock(YenMutex* m) { pthread_mutex_lock(&m->m); }
void yen_mutex_unlock(YenMutex* m) { pthread_mutex_unlock(&m->m); }
int8_t yen_mutex_try_lock(YenMutex* m) { return pthread_mutex_trylock(&m->m) == 0; }
void yen_mutex_release(YenMutex* m) {
    if (!yen_rc_dec(m)) return;
    pthread_mutex_destroy(&m->m);
    yen_rc_free(m);
}

/* Blocks until every goroutine has finished. */
void yen_wait_all(void) {
    pthread_mutex_lock(&yen_go_mtx);
    while (yen_goroutines > 0) pthread_cond_wait(&yen_go_cv, &yen_go_mtx);
    pthread_mutex_unlock(&yen_go_mtx);
}

void yen_sleep_ms(int64_t ms) { if (ms > 0) usleep((useconds_t)(ms * 1000)); }

/* select: every channel operation bumps a global epoch and wakes waiters,
   so a select can sleep until something may have become ready. */
static pthread_mutex_t yen_sel_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t yen_sel_cv = PTHREAD_COND_INITIALIZER;
static uint64_t yen_sel_epoch = 0;
static void yen_sel_notify(void) {
    pthread_mutex_lock(&yen_sel_mtx);
    yen_sel_epoch++;
    pthread_cond_broadcast(&yen_sel_cv);
    pthread_mutex_unlock(&yen_sel_mtx);
}
uint64_t yen_select_epoch(void) {
    pthread_mutex_lock(&yen_sel_mtx);
    uint64_t e = yen_sel_epoch;
    pthread_mutex_unlock(&yen_sel_mtx);
    return e;
}
/* Waits until the epoch moves past `seen` (1) or the deadline in ms since
   the epoch of yen_time_now passes (0). deadline < 0: no deadline. */
int8_t yen_select_wait(uint64_t seen, double deadline_ms) {
    pthread_mutex_lock(&yen_sel_mtx);
    int8_t woke = 1;
    while (yen_sel_epoch == seen) {
        if (deadline_ms < 0) { pthread_cond_wait(&yen_sel_cv, &yen_sel_mtx); continue; }
        struct timespec ts;
        ts.tv_sec = (time_t)(deadline_ms / 1000.0);
        ts.tv_nsec = (long)((deadline_ms - (double)ts.tv_sec * 1000.0) * 1e6);
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if (pthread_cond_timedwait(&yen_sel_cv, &yen_sel_mtx, &ts) != 0) {
            woke = yen_sel_epoch != seen;
            break;
        }
    }
    pthread_mutex_unlock(&yen_sel_mtx);
    return woke;
}

typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t not_empty, not_full, taken;
    int64_t cap, esz, head, count, closed, waiting;
    uint64_t sent, received;
    void (*drop)(void*);
    char* buf;
} YenChan;

YenChan* yen_chan_new(int64_t cap, int64_t esz, void (*drop)(void*)) {
    if (cap < 0) cap = 0;
    YenChan* c = (YenChan*)yen_rc_alloc(sizeof(YenChan));
    pthread_mutex_init(&c->mtx, NULL);
    pthread_cond_init(&c->not_empty, NULL);
    pthread_cond_init(&c->not_full, NULL);
    pthread_cond_init(&c->taken, NULL);
    c->cap = cap;
    c->esz = esz;
    c->head = c->count = c->closed = c->waiting = 0;
    c->sent = c->received = 0;
    c->drop = drop;
    c->buf = (char*)yen_xmalloc((size_t)((cap ? cap : 1) * esz));
    return c;
}

/* Moves *val into the channel. Returns 0 if the channel is closed (the
   value is then still owned by the caller). */
int8_t yen_chan_send(YenChan* c, const void* val) {
    int64_t slots = c->cap ? c->cap : 1;
    pthread_mutex_lock(&c->mtx);
    while (!c->closed && c->count >= slots) pthread_cond_wait(&c->not_full, &c->mtx);
    if (c->closed) { pthread_mutex_unlock(&c->mtx); return 0; }
    memcpy(c->buf + ((c->head + c->count) % slots) * c->esz, val, (size_t)c->esz);
    c->count++;
    uint64_t ticket = ++c->sent;
    pthread_cond_signal(&c->not_empty);
    yen_sel_notify();
    if (c->cap == 0)  /* rendezvous: wait for a receiver */
        while (c->received < ticket && !c->closed) pthread_cond_wait(&c->taken, &c->mtx);
    pthread_mutex_unlock(&c->mtx);
    return 1;
}

/* Non-blocking send: moves *val in only if there is room now (for an
   unbuffered channel: a receiver is already waiting). */
int8_t yen_chan_try_send(YenChan* c, const void* val) {
    int64_t slots = c->cap ? c->cap : 1;
    pthread_mutex_lock(&c->mtx);
    int ok = !c->closed && c->count < slots && (c->cap > 0 || c->waiting > c->count);
    if (ok) {
        memcpy(c->buf + ((c->head + c->count) % slots) * c->esz, val, (size_t)c->esz);
        c->count++;
        c->sent++;
        pthread_cond_signal(&c->not_empty);
    }
    pthread_mutex_unlock(&c->mtx);
    if (ok) yen_sel_notify();
    return (int8_t)ok;
}

/* Closed and drained: a receive can never succeed again. */
int8_t yen_chan_done(YenChan* c) {
    pthread_mutex_lock(&c->mtx);
    int8_t d = c->closed && c->count == 0;
    pthread_mutex_unlock(&c->mtx);
    return d;
}

static int8_t yen_chan_take(YenChan* c, void* out, int block) {
    int64_t slots = c->cap ? c->cap : 1;
    pthread_mutex_lock(&c->mtx);
    if (block && c->count == 0 && !c->closed) {
        c->waiting++;
        pthread_mutex_unlock(&c->mtx);
        yen_sel_notify();  /* a select may now be able to send to us */
        pthread_mutex_lock(&c->mtx);
        while (c->count == 0 && !c->closed) pthread_cond_wait(&c->not_empty, &c->mtx);
        c->waiting--;
    }
    if (c->count == 0) { pthread_mutex_unlock(&c->mtx); return 0; }
    memcpy(out, c->buf + c->head * c->esz, (size_t)c->esz);
    c->head = (c->head + 1) % slots;
    c->count--;
    c->received++;
    pthread_cond_signal(&c->not_full);
    pthread_cond_broadcast(&c->taken);
    pthread_mutex_unlock(&c->mtx);
    yen_sel_notify();
    return 1;
}

/* Blocking receive: 1 with the value moved to *out, or 0 once the channel
   is closed and drained. */
int8_t yen_chan_recv(YenChan* c, void* out) { return yen_chan_take(c, out, 1); }
int8_t yen_chan_try_recv(YenChan* c, void* out) { return yen_chan_take(c, out, 0); }

void yen_chan_close(YenChan* c) {
    pthread_mutex_lock(&c->mtx);
    c->closed = 1;
    pthread_cond_broadcast(&c->not_empty);
    pthread_cond_broadcast(&c->not_full);
    pthread_cond_broadcast(&c->taken);
    pthread_mutex_unlock(&c->mtx);
    yen_sel_notify();
}

int64_t yen_chan_len(YenChan* c) {
    pthread_mutex_lock(&c->mtx);
    int64_t n = c->count;
    pthread_mutex_unlock(&c->mtx);
    return n;
}

void yen_chan_release(YenChan* c) {
    if (!yen_rc_dec(c)) return;
    int64_t slots = c->cap ? c->cap : 1;
    if (c->drop)
        for (int64_t i = 0; i < c->count; ++i) c->drop(c->buf + ((c->head + i) % slots) * c->esz);
    free(c->buf);
    pthread_mutex_destroy(&c->mtx);
    pthread_cond_destroy(&c->not_empty);
    pthread_cond_destroy(&c->not_full);
    pthread_cond_destroy(&c->taken);
    yen_rc_free(c);
}

/* ---- program arguments and raw pointers ---- */
static int yen_argc = 0;
static char** yen_argv = NULL;
void yen_set_args(int32_t argc, char** argv) { yen_argc = argc; yen_argv = argv; yen_leakcheck_init(); }

YenArray* yen_args(void) {  /* [string] of the command-line arguments (without the program) */
    YenArray* a = yen_array_new(sizeof(char*), yen_argc);
    for (int i = 1; i < yen_argc; ++i) *(char**)yen_array_push_slot(a, sizeof(char*)) = yen_str_from_c(yen_argv[i]);
    return a;
}

char* yen_ptr_to_str(void* p) {
    char buf[32];
    snprintf(buf, sizeof buf, "%p", p);
    return yen_str_from_c(buf);
}

/* ---- errors (throw / catch) ----
 * The pending error of the current thread: a +1 YEN string, or NULL.
 * Generated code tests it after calls to functions that may throw. */
_Thread_local void* yen_err = 0;
_Thread_local int64_t yen_err_line = 0;

static void yen_raise_c(const char* msg) {
    if (yen_err) yen_release_str(yen_err);
    yen_err = yen_str_from_c(msg);
}

char* yen_bounds_msg(int64_t index, int64_t len) {
    char buf[160];
    snprintf(buf, sizeof buf, "index out of bounds: the len is %lld but the index is %lld",
             (long long)len, (long long)index);
    return yen_str_from_c(buf);
}

int64_t yen_str_to_i64_e(const char* s) {
    char* end;
    while (isspace((unsigned char)*s)) s++;
    long long v = strtoll(s, &end, 10);
    if (end == s) {
        char buf[256];
        snprintf(buf, sizeof buf, "cannot convert string '%.200s' to int", s);
        yen_raise_c(buf);
        return 0;
    }
    return (int64_t)v;
}

double yen_str_to_f64_e(const char* s) {
    char* end;
    double v = strtod(s, &end);
    if (end == s) {
        char buf[256];
        snprintf(buf, sizeof buf, "cannot convert string '%.200s' to float", s);
        yen_raise_c(buf);
        return 0;
    }
    return v;
}

/* Like yen_map_get_or_panic, but raises a catchable error (and returns
 * NULL, which the caller never dereferences). */
void* yen_map_get_e(YenMap* m, const char* k) {
    void* p = yen_map_get(m, k);
    if (!p) {
        char buf[300];
        snprintf(buf, sizeof buf, "key not found: \"%.250s\"", k);
        yen_raise_c(buf);
    }
    return p;
}

/* ================================================================ stdlib
 * Files, OS, paths, extra string functions, time, and the JSON reader used
 * by the generated `json_parse` decoders. */
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

int8_t yen_fs_exists(const char* p) { struct stat st; return stat(p, &st) == 0; }
int8_t yen_fs_is_file(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }
int8_t yen_fs_is_dir(const char* p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
int64_t yen_fs_size(const char* p) { struct stat st; return stat(p, &st) == 0 ? (int64_t)st.st_size : -1; }
int8_t yen_fs_mkdir(const char* p) { return mkdir(p, 0755) == 0 || errno == EEXIST; }
int8_t yen_fs_remove(const char* p) { return remove(p) == 0; }

static int yen_cmp_cstr(const void* a, const void* b) { return strcmp(*(char* const*)a, *(char* const*)b); }

YenArray* yen_fs_list_dir(const char* p) {  /* sorted names, without . and .. */
    YenArray* a = yen_array_new(sizeof(char*), 8);
    DIR* d = opendir(p);
    if (!d) return a;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        *(char**)yen_array_push_slot(a, sizeof(char*)) = yen_str_from_c(e->d_name);
    }
    closedir(d);
    qsort(a->data, (size_t)a->len, sizeof(char*), yen_cmp_cstr);
    return a;
}

int8_t yen_fs_copy(const char* from, const char* to) {
    FILE* in = fopen(from, "rb");
    if (!in) return 0;
    FILE* out = fopen(to, "wb");
    if (!out) { fclose(in); return 0; }
    char buf[65536];
    size_t n;
    int8_t ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in);
    fclose(out);
    return ok;
}

char* yen_fs_abs_path(const char* p) {
    char buf[4096];
    if (realpath(p, buf)) return yen_str_from_c(buf);
    return yen_str_from_c(p);
}

YenArray* yen_read_lines(const char* path) {
    YenArray* a = yen_array_new(sizeof(char*), 16);
    FILE* f = fopen(path, "rb");
    if (!f) return a;
    char* line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) >= 0) {
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        *(char**)yen_array_push_slot(a, sizeof(char*)) = yen_strndup(line, (size_t)n);
    }
    free(line);
    fclose(f);
    return a;
}

char* yen_os_cwd(void) {
    char buf[4096];
    return yen_str_from_c(getcwd(buf, sizeof buf) ? buf : "");
}

char* yen_os_platform(void) {
#if defined(__APPLE__)
    return yen_str_from_c("macos");
#elif defined(__linux__)
    return yen_str_from_c("linux");
#elif defined(_WIN32)
    return yen_str_from_c("windows");
#else
    return yen_str_from_c("unknown");
#endif
}

char* yen_os_arch(void) {
#if defined(__aarch64__) || defined(__arm64__)
    return yen_str_from_c("arm64");
#elif defined(__x86_64__)
    return yen_str_from_c("x86_64");
#else
    return yen_str_from_c("unknown");
#endif
}

char* yen_os_hostname(void) {
    char buf[256];
    if (gethostname(buf, sizeof buf) != 0) buf[0] = 0;
    buf[sizeof buf - 1] = 0;
    return yen_str_from_c(buf);
}

int64_t yen_os_pid(void) { return (int64_t)getpid(); }

char* yen_os_exec(const char* cmd) {  /* standard output of a shell command */
    fflush(stdout);
    FILE* p = popen(cmd, "r");
    if (!p) return yen_str_from_c("");
    size_t cap = 256, len = 0;
    char* buf = (char*)yen_xmalloc(cap);
    size_t n;
    while ((n = fread(buf + len, 1, cap - len - 1, p)) > 0) {
        len += n;
        if (cap - len < 2) { cap *= 2; buf = (char*)realloc(buf, cap); }
    }
    pclose(p);
    char* r = yen_strndup(buf, len);
    free(buf);
    return r;
}

int64_t yen_os_exec_status(const char* cmd) {
    fflush(stdout);
    int rc = system(cmd);
    if (rc == -1) return -1;
    return (int64_t)((rc >> 8) & 0xff);
}

char* yen_env_get(const char* name) { const char* v = getenv(name); return yen_str_from_c(v ? v : ""); }
void yen_env_set(const char* name, const char* value) { setenv(name, value, 1); }

char* yen_path_join(const char* a, const char* b) {
    size_t la = strlen(a);
    if (!la || b[0] == '/') return yen_str_from_c(b);
    int slash = a[la - 1] == '/';
    char* r = yen_str_alloc(la + strlen(b) + 1);
    strcpy(r, a);
    if (!slash) strcat(r, "/");
    strcat(r, b);
    return r;
}

static const char* yen_base_start(const char* p) { const char* s = strrchr(p, '/'); return s ? s + 1 : p; }
char* yen_path_basename(const char* p) { return yen_str_from_c(yen_base_start(p)); }
char* yen_path_dirname(const char* p) {
    const char* s = strrchr(p, '/');
    if (!s) return yen_str_from_c(".");
    if (s == p) return yen_str_from_c("/");
    return yen_strndup(p, (size_t)(s - p));
}
char* yen_path_extension(const char* p) {
    const char* base = yen_base_start(p);
    const char* dot = strrchr(base, '.');
    return yen_str_from_c(dot && dot != base ? dot : "");
}
char* yen_path_stem(const char* p) {
    const char* base = yen_base_start(p);
    const char* dot = strrchr(base, '.');
    return dot && dot != base ? yen_strndup(base, (size_t)(dot - base)) : yen_str_from_c(base);
}
int8_t yen_path_is_absolute(const char* p) { return p[0] == '/'; }

static char* yen_pad(const char* s, int64_t width, const char* fill, int left) {
    size_t ls = strlen(s), lf = strlen(fill);
    if ((int64_t)ls >= width || lf == 0) return yen_str_from_c(s);
    size_t pad = (size_t)width - ls;
    char* r = yen_str_alloc((size_t)width);
    char* w = r;
    if (!left) { memcpy(w, s, ls); w += ls; }
    for (size_t i = 0; i < pad; ++i) *w++ = fill[i % lf];
    if (left) { memcpy(w, s, ls); w += ls; }
    *w = 0;
    return r;
}
char* yen_str_pad_left(const char* s, int64_t w, const char* f) { return yen_pad(s, w, f, 1); }
char* yen_str_pad_right(const char* s, int64_t w, const char* f) { return yen_pad(s, w, f, 0); }
char* yen_str_reverse(const char* s) {
    size_t n = strlen(s);
    char* r = yen_str_alloc(n);
    for (size_t i = 0; i < n; ++i) r[i] = s[n - 1 - i];
    r[n] = 0;
    return r;
}
int64_t yen_str_count(const char* s, const char* sub) {
    size_t ls = strlen(sub);
    if (!ls) return 0;
    int64_t c = 0;
    for (const char* p = strstr(s, sub); p; p = strstr(p + ls, sub)) c++;
    return c;
}
int8_t yen_str_is_numeric(const char* s) {
    if (!*s) return 0;
    char* end;
    strtod(s, &end);
    return *end == 0;
}
char* yen_str_from_char_code(int64_t c) { char b[2] = {(char)c, 0}; return yen_strndup(b, 1); }
int64_t yen_str_char_code(const char* s, int64_t i) {
    int64_t n = (int64_t)strlen(s);
    return i >= 0 && i < n ? (int64_t)(unsigned char)s[i] : -1;
}

double yen_time_now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0; }
int64_t yen_time_timestamp(void) { return (int64_t)time(NULL); }

/* ---- testing helpers (same output as the interpreter's `testing` module) ---- */
static int64_t yen_test_pass = 0, yen_test_fail = 0;
void yen_test_describe(const char* name) { printf("\n=== %s ===\n", name); }
void yen_test_it(const char* name) { printf("  - %s ", name); }
void yen_test_check(int8_t ok, const char* failText, const char* error) {
    if (ok) { yen_test_pass++; printf("[PASS]\n"); return; }
    yen_test_fail++;
    printf("[FAIL] %s\n", failText);
    yen_raise_c(error);
}
void yen_test_reset(void) { yen_test_pass = yen_test_fail = 0; }
YenMap* yen_test_summary(void) {
    printf("\n--- Test Summary ---\n  Passed: %lld\n  Failed: %lld\n  Total:  %lld\n",
           (long long)yen_test_pass, (long long)yen_test_fail, (long long)(yen_test_pass + yen_test_fail));
    if (yen_test_fail == 0) printf("  All tests passed!\n");
    YenMap* m = yen_map_new(sizeof(int64_t));
    *(int64_t*)yen_map_put_slot(m, "passed") = yen_test_pass;
    *(int64_t*)yen_map_put_slot(m, "failed") = yen_test_fail;
    *(int64_t*)yen_map_put_slot(m, "total") = yen_test_pass + yen_test_fail;
    *(int64_t*)yen_map_put_slot(m, "pass") = yen_test_pass;
    *(int64_t*)yen_map_put_slot(m, "fail") = yen_test_fail;
    return m;
}

/* ---- ANSI colors ---- */
char* yen_color(const char* code, const char* text) {
    size_t lc = strlen(code), lt = strlen(text);
    char* r = yen_str_alloc(lc + lt + 7);
    sprintf(r, "\033[%sm%s\033[0m", code, text);
    return r;
}
char* yen_color_rgb(int64_t red, int64_t green, int64_t blue, const char* text) {
    char code[32];
    snprintf(code, sizeof code, "38;2;%d;%d;%d", (int)red, (int)green, (int)blue);
    return yen_color(code, text);
}

/* ---- CSV (RFC 4180 quoting) ---- */
static YenArray* yen_csv_line(const char* s, size_t n) {
    YenArray* row = yen_array_new(sizeof(char*), 8);
    size_t cap = 64, len = 0;
    char* field = (char*)yen_xmalloc(cap);
    int quoted = 0;
    for (size_t i = 0; i <= n; ++i) {
        char c = i < n ? s[i] : ',';
        if (quoted) {
            if (c == '"' && i + 1 < n && s[i + 1] == '"') { c = '"'; ++i; }
            else if (c == '"') { quoted = 0; continue; }
            else if (i == n) { c = ','; quoted = 0; }
            else goto add;
        }
        if (!quoted && c == '"') { quoted = 1; continue; }
        if (!quoted && c == ',') {
            *(char**)yen_array_push_slot(row, sizeof(char*)) = yen_strndup(field, len);
            len = 0;
            continue;
        }
    add:
        if (len + 1 >= cap) { cap *= 2; field = (char*)realloc(field, cap); }
        field[len++] = c;
    }
    free(field);
    return row;
}

/* [[string]]: one array per non-empty line (quoted fields may hold commas). */
YenArray* yen_csv_parse(const char* text) {
    YenArray* rows = yen_array_new(sizeof(YenArray*), 8);
    const char* p = text;
    while (*p) {
        const char* start = p;
        int quoted = 0;
        while (*p && (quoted || (*p != '\n' && *p != '\r'))) { if (*p == '"') quoted = !quoted; p++; }
        size_t n = (size_t)(p - start);
        if (n) *(YenArray**)yen_array_push_slot(rows, sizeof(YenArray*)) = yen_csv_line(start, n);
        if (*p == '\r') p++;
        if (*p == '\n') p++;
    }
    return rows;
}

YenArray* yen_csv_read(const char* path) {
    char* text = yen_read_file(path);
    YenArray* rows = yen_csv_parse(text);
    yen_release_str(text);
    return rows;
}

char* yen_csv_stringify(YenArray* rows) {
    size_t cap = 256, len = 0;
    char* out = (char*)yen_xmalloc(cap);
    for (int64_t r = 0; r < rows->len; ++r) {
        YenArray* row = *(YenArray**)(rows->data + r * sizeof(YenArray*));
        for (int64_t c = 0; c < row->len; ++c) {
            const char* f = *(char**)(row->data + c * sizeof(char*));
            int needs = strpbrk(f, ",\"\n\r") != NULL;
            size_t need = strlen(f) * 2 + 4;
            if (len + need + 2 >= cap) { cap = (len + need + 2) * 2; out = (char*)realloc(out, cap); }
            if (c) out[len++] = ',';
            if (needs) out[len++] = '"';
            for (const char* q = f; *q; ++q) {
                if (*q == '"' && needs) out[len++] = '"';
                out[len++] = *q;
            }
            if (needs) out[len++] = '"';
        }
        if (len + 2 >= cap) { cap *= 2; out = (char*)realloc(out, cap); }
        out[len++] = '\n';
    }
    char* r = yen_strndup(out, len);
    free(out);
    return r;
}

int8_t yen_csv_write(const char* path, YenArray* rows) {
    char* text = yen_csv_stringify(rows);
    int8_t ok = yen_write_file(path, text, 0);
    yen_release_str(text);
    return ok;
}

/* ---- JSON ---- */
char* yen_json_quote(const char* s) {
    size_t n = strlen(s), cap = n + 2;
    for (size_t i = 0; i < n; ++i) if (s[i] == '"' || s[i] == '\\' || (unsigned char)s[i] < 0x20) cap += 6;
    char* r = yen_str_alloc(cap);
    char* w = r;
    *w++ = '"';
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') { *w++ = '\\'; *w++ = '"'; }
        else if (c == '\\') { *w++ = '\\'; *w++ = '\\'; }
        else if (c == '\n') { *w++ = '\\'; *w++ = 'n'; }
        else if (c == '\t') { *w++ = '\\'; *w++ = 't'; }
        else if (c == '\r') { *w++ = '\\'; *w++ = 'r'; }
        else if (c < 0x20) { w += sprintf(w, "\\u%04x", c); }
        else *w++ = (char)c;
    }
    *w++ = '"';
    *w = 0;
    return r;
}

char* yen_json_number(double d) {  /* integral values print without a fraction */
    char buf[64];
    if (d == (double)(int64_t)d && d > -1e15 && d < 1e15) snprintf(buf, sizeof buf, "%lld", (long long)d);
    else snprintf(buf, sizeof buf, "%.17g", d);
    return yen_str_from_c(buf);
}

typedef struct { const char* s; size_t pos; int failed; char msg[200]; } YenJson;

YenJson* yen_json_begin(const char* s) {
    YenJson* j = (YenJson*)yen_xmalloc(sizeof(YenJson));
    j->s = s; j->pos = 0; j->failed = 0; j->msg[0] = 0;
    return j;
}
void yen_json_fail(YenJson* j, const char* what) {
    if (j->failed) return;
    j->failed = 1;
    snprintf(j->msg, sizeof j->msg, "invalid JSON at offset %zu: %s", j->pos, what);
}
int8_t yen_json_failed(YenJson* j) { return (int8_t)j->failed; }
static void yen_json_ws(YenJson* j) { while (j->s[j->pos] && isspace((unsigned char)j->s[j->pos])) j->pos++; }
/* Consumes `c` (after whitespace) if it is next. */
int8_t yen_json_eat(YenJson* j, int8_t c) {
    if (j->failed) return 0;
    yen_json_ws(j);
    if (j->s[j->pos] == (char)c) { j->pos++; return 1; }
    return 0;
}
void yen_json_expect(YenJson* j, int8_t c) {
    if (j->failed) return;
    if (!yen_json_eat(j, c)) { char m[32]; snprintf(m, sizeof m, "expected '%c'", (char)c); yen_json_fail(j, m); }
}
int8_t yen_json_null(YenJson* j) {
    if (j->failed) return 0;
    yen_json_ws(j);
    if (!strncmp(j->s + j->pos, "null", 4)) { j->pos += 4; return 1; }
    return 0;
}
int8_t yen_json_bool(YenJson* j) {
    if (j->failed) return 0;
    yen_json_ws(j);
    if (!strncmp(j->s + j->pos, "true", 4)) { j->pos += 4; return 1; }
    if (!strncmp(j->s + j->pos, "false", 5)) { j->pos += 5; return 0; }
    yen_json_fail(j, "expected true or false");
    return 0;
}
double yen_json_float(YenJson* j) {
    if (j->failed) return 0;
    yen_json_ws(j);
    char* end;
    double d = strtod(j->s + j->pos, &end);
    if (end == j->s + j->pos) { yen_json_fail(j, "expected a number"); return 0; }
    j->pos = (size_t)(end - j->s);
    return d;
}
int64_t yen_json_int(YenJson* j) {
    double d = yen_json_float(j);
    if (!j->failed && d != (double)(int64_t)d) yen_json_fail(j, "expected an integer");
    return (int64_t)d;
}
char* yen_json_string(YenJson* j) {
    if (j->failed) return yen_str_from_c("");
    yen_json_ws(j);
    if (j->s[j->pos] != '"') { yen_json_fail(j, "expected a string"); return yen_str_from_c(""); }
    j->pos++;
    size_t cap = 16, len = 0;
    char* buf = (char*)yen_xmalloc(cap);
    for (;;) {
        char c = j->s[j->pos];
        if (!c) { yen_json_fail(j, "unterminated string"); break; }
        j->pos++;
        if (c == '"') break;
        if (c == '\\') {
            char e = j->s[j->pos++];
            switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    unsigned v = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = j->s[j->pos++];
                        v = v * 16 + (unsigned)(isdigit((unsigned char)h) ? h - '0' : (tolower((unsigned char)h) - 'a' + 10));
                    }
                    /* UTF-8 encode (BMP only) */
                    if (len + 4 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                    if (v < 0x80) buf[len++] = (char)v;
                    else if (v < 0x800) { buf[len++] = (char)(0xC0 | (v >> 6)); buf[len++] = (char)(0x80 | (v & 0x3F)); }
                    else { buf[len++] = (char)(0xE0 | (v >> 12)); buf[len++] = (char)(0x80 | ((v >> 6) & 0x3F)); buf[len++] = (char)(0x80 | (v & 0x3F)); }
                    continue;
                }
                default: c = e; break;
            }
        }
        if (len + 2 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
        buf[len++] = c;
    }
    char* r = yen_strndup(buf, len);
    free(buf);
    return r;
}
/* Skips one value of any kind (unknown object fields). */
void yen_json_skip(YenJson* j) {
    if (j->failed) return;
    yen_json_ws(j);
    char c = j->s[j->pos];
    if (c == '"') { yen_release_str(yen_json_string(j)); return; }
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        j->pos++;
        if (yen_json_eat(j, close)) return;
        do {
            if (c == '{') { yen_release_str(yen_json_string(j)); yen_json_expect(j, ':'); }
            yen_json_skip(j);
        } while (!j->failed && yen_json_eat(j, ','));
        yen_json_expect(j, close);
        return;
    }
    if (yen_json_null(j)) return;
    if (c == 't' || c == 'f') { yen_json_bool(j); return; }
    yen_json_float(j);
}
/* Finishes parsing: returns NULL on success, or the error message (+1). */
char* yen_json_finish(YenJson* j) {
    if (!j->failed) {
        yen_json_ws(j);
        if (j->s[j->pos]) yen_json_fail(j, "unexpected trailing characters");
    }
    char* r = j->failed ? yen_str_from_c(j->msg) : NULL;
    free(j);
    return r;
}

/* ---- TCP sockets (errors are raised as catchable YEN errors) ---- */
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

static int64_t yen_sock_fail(const char* what) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s: %s", what, strerror(errno));
    yen_raise_c(buf);
    return -1;
}

int64_t yen_socket_tcp(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return yen_sock_fail("socket_tcp");
    return fd;
}

static int yen_resolve(const char* host, int port, struct sockaddr_in* addr) {
    memset(addr, 0, sizeof *addr);
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t)port);
    if (!host[0] || !strcmp(host, "0.0.0.0")) { addr->sin_addr.s_addr = INADDR_ANY; return 1; }
    if (inet_pton(AF_INET, host, &addr->sin_addr) == 1) return 1;
    struct hostent* he = gethostbyname(host);
    if (!he || !he->h_addr_list[0]) return 0;
    memcpy(&addr->sin_addr, he->h_addr_list[0], sizeof addr->sin_addr);
    return 1;
}

int8_t yen_socket_bind(int64_t fd, const char* host, int64_t port) {
    struct sockaddr_in addr;
    if (!yen_resolve(host, (int)port, &addr)) { yen_raise_c("socket_bind: unknown host"); return 0; }
    int opt = 1;
    setsockopt((int)fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof opt);
    if (bind((int)fd, (struct sockaddr*)&addr, sizeof addr) < 0) { yen_sock_fail("socket_bind"); return 0; }
    return 1;
}

int8_t yen_socket_listen(int64_t fd, int64_t backlog) {
    if (listen((int)fd, backlog > 0 ? (int)backlog : 16) < 0) { yen_sock_fail("socket_listen"); return 0; }
    return 1;
}

/* Accepts a connection; *peer receives "address:port" (+1, "" on error). */
int64_t yen_socket_accept(int64_t fd, char** peer) {
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    int c = accept((int)fd, (struct sockaddr*)&addr, &len);
    if (c < 0) { *peer = yen_str_from_c(""); return yen_sock_fail("socket_accept"); }
    char buf[64];
    snprintf(buf, sizeof buf, "%s:%d", inet_ntoa(addr.sin_addr), (int)ntohs(addr.sin_port));
    *peer = yen_str_from_c(buf);
    return c;
}

int8_t yen_socket_connect(int64_t fd, const char* host, int64_t port) {
    struct sockaddr_in addr;
    if (!yen_resolve(host, (int)port, &addr)) { yen_raise_c("socket_connect: unknown host"); return 0; }
    if (connect((int)fd, (struct sockaddr*)&addr, sizeof addr) < 0) { yen_sock_fail("socket_connect"); return 0; }
    return 1;
}

int64_t yen_socket_send(int64_t fd, const char* data) {
    size_t n = strlen(data), sent = 0;
    while (sent < n) {
        ssize_t k = send((int)fd, data + sent, n - sent, 0);
        if (k < 0) return yen_sock_fail("socket_send");
        sent += (size_t)k;
    }
    return (int64_t)sent;
}

char* yen_socket_recv(int64_t fd, int64_t maxlen) {
    if (maxlen <= 0) maxlen = 4096;
    char* buf = (char*)yen_xmalloc((size_t)maxlen);
    ssize_t k = recv((int)fd, buf, (size_t)maxlen, 0);
    char* r;
    if (k < 0) { free(buf); yen_sock_fail("socket_recv"); return yen_str_from_c(""); }
    r = yen_strndup(buf, (size_t)k);
    free(buf);
    return r;
}

int8_t yen_socket_close(int64_t fd) { return close((int)fd) == 0; }

/* UDP */
int64_t yen_socket_udp(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return yen_sock_fail("socket_udp");
    return fd;
}

int64_t yen_socket_send_to(int64_t fd, const char* host, int64_t port, const char* data) {
    struct sockaddr_in addr;
    if (!yen_resolve(host, (int)port, &addr)) { yen_raise_c("socket_send_to: unknown host"); return -1; }
    ssize_t k = sendto((int)fd, data, strlen(data), 0, (struct sockaddr*)&addr, sizeof addr);
    if (k < 0) return yen_sock_fail("socket_send_to");
    return (int64_t)k;
}

/* Receives one datagram; *peer receives "address:port" (+1). */
char* yen_socket_recv_from(int64_t fd, int64_t maxlen, char** peer) {
    if (maxlen <= 0) maxlen = 65536;
    char* buf = (char*)yen_xmalloc((size_t)maxlen);
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    ssize_t k = recvfrom((int)fd, buf, (size_t)maxlen, 0, (struct sockaddr*)&addr, &len);
    if (k < 0) {
        free(buf);
        *peer = yen_str_from_c("");
        yen_sock_fail("socket_recv_from");
        return yen_str_from_c("");
    }
    char p[64];
    snprintf(p, sizeof p, "%s:%d", inet_ntoa(addr.sin_addr), (int)ntohs(addr.sin_port));
    *peer = yen_str_from_c(p);
    char* r = yen_strndup(buf, (size_t)k);
    free(buf);
    return r;
}

/* ---- datetime: timestamps are float seconds since the epoch (local time) ---- */
double yen_datetime_now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }

char* yen_datetime_format(double ts, const char* fmt) {
    time_t t = (time_t)ts;
    struct tm tmv;
    char buf[512];
    if (!localtime_r(&t, &tmv) || !strftime(buf, sizeof buf, fmt, &tmv)) return yen_str_from_c("");
    return yen_str_from_c(buf);
}

double yen_datetime_parse(const char* s, const char* fmt) {
    struct tm tmv;
    memset(&tmv, 0, sizeof tmv);
    tmv.tm_isdst = -1;
    if (!strptime(s, fmt, &tmv)) return 0.0;
    return (double)mktime(&tmv);
}

int64_t yen_datetime_part(double ts, int64_t part) {
    time_t t = (time_t)ts;
    struct tm tmv;
    if (!localtime_r(&t, &tmv)) return 0;
    switch (part) {
        case 0: return tmv.tm_year + 1900;
        case 1: return tmv.tm_mon + 1;
        case 2: return tmv.tm_mday;
        case 3: return tmv.tm_hour;
        case 4: return tmv.tm_min;
        case 5: return tmv.tm_sec;
        default: return tmv.tm_wday;  /* 0 = Sunday */
    }
}
double yen_datetime_add(double ts, double secs) { return ts + secs; }
double yen_datetime_diff(double a, double b) { return a - b; }

/* ---- HTTP server (plain HTTP/1.1 over the sockets above) ---- */
static void yen_map_set_str(YenMap* m, const char* k, const char* v) {
    char** old = (char**)yen_map_get(m, k);
    char* nv = yen_str_from_c(v);
    if (old) { yen_release_str(*old); *old = nv; }
    else *(char**)yen_map_put_slot(m, k) = nv;
}

typedef struct { int64_t client; char* method; char* path; YenMap* headers; char* body; } YenHttpRequest;
typedef struct { int64_t status; char* body; YenMap* headers; } YenHttpResponse;

int64_t yen_http_server(int64_t port) {
    int64_t fd = yen_socket_tcp();
    if (fd < 0) return -1;
    if (!yen_socket_bind(fd, "0.0.0.0", port) || !yen_socket_listen(fd, 64)) { close((int)fd); return -1; }
    return fd;
}

/* Waits for the next request; header names are lowercase. */
void yen_http_next(int64_t srv, YenHttpRequest* out) {
    out->client = -1;
    out->headers = yen_map_new(sizeof(char*));
    int c = accept((int)srv, NULL, NULL);
    if (c < 0) {
        out->method = yen_str_from_c(""); out->path = yen_str_from_c(""); out->body = yen_str_from_c("");
        yen_sock_fail("http_server_next");
        return;
    }
    out->client = c;
    size_t cap = 8192, len = 0;
    char* buf = (char*)yen_xmalloc(cap + 1);
    char* end = NULL;
    while (!end && len < (1u << 20)) {
        if (len == cap) { cap *= 2; buf = (char*)realloc(buf, cap + 1); }
        ssize_t n = recv(c, buf + len, cap - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = 0;
        end = strstr(buf, "\r\n\r\n");
    }
    buf[len] = 0;
    char method[16] = "", path[4096] = "";
    sscanf(buf, "%15s %4095s", method, path);
    out->method = yen_str_from_c(method);
    out->path = yen_str_from_c(path);
    long contentLength = 0;
    char* line = strstr(buf, "\r\n");
    while (line && end && line < end) {
        line += 2;
        char* eol = strstr(line, "\r\n");
        if (!eol || line == eol) break;
        char* colon = memchr(line, ':', (size_t)(eol - line));
        if (colon) {
            char key[256], val[4096];
            size_t kl = (size_t)(colon - line) < sizeof key - 1 ? (size_t)(colon - line) : sizeof key - 1;
            for (size_t i = 0; i < kl; ++i) key[i] = (char)tolower((unsigned char)line[i]);
            key[kl] = 0;
            char* v = colon + 1;
            while (v < eol && *v == ' ') v++;
            size_t vl = (size_t)(eol - v) < sizeof val - 1 ? (size_t)(eol - v) : sizeof val - 1;
            memcpy(val, v, vl);
            val[vl] = 0;
            yen_map_set_str(out->headers, key, val);
            if (!strcmp(key, "content-length")) contentLength = atol(val);
        }
        line = eol;
    }
    size_t bodyStart = end ? (size_t)(end - buf) + 4 : len;
    size_t have = len - bodyStart;
    while ((long)have < contentLength) {
        if (bodyStart + (size_t)contentLength > cap) { cap = bodyStart + (size_t)contentLength; buf = (char*)realloc(buf, cap + 1); }
        ssize_t n = recv(c, buf + len, cap - len, 0);
        if (n <= 0) break;
        len += (size_t)n;
        have = len - bodyStart;
    }
    out->body = yen_strndup(buf + bodyStart, have);
    free(buf);
}

static const char* yen_status_text(int64_t s) {
    switch (s) {
        case 200: return "OK"; case 201: return "Created"; case 204: return "No Content";
        case 301: return "Moved Permanently"; case 302: return "Found"; case 304: return "Not Modified";
        case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden";
        case 404: return "Not Found"; case 405: return "Method Not Allowed"; case 409: return "Conflict";
        case 500: return "Internal Server Error"; default: return "OK";
    }
}

/* Sends the response and closes the connection. */
void yen_http_respond(int64_t client, int64_t status, YenMap* headers, const char* body) {
    size_t bl = strlen(body);
    size_t cap = 512 + bl;
    for (int64_t i = 0; headers && i < headers->count; ++i)
        if (headers->live[i]) cap += strlen(headers->keys[i]) + strlen(*(char**)(headers->vals + i * headers->vsize)) + 4;
    char* r = (char*)yen_xmalloc(cap);
    int n = snprintf(r, cap, "HTTP/1.1 %lld %s\r\n", (long long)status, yen_status_text(status));
    int hasType = 0;
    for (int64_t i = 0; headers && i < headers->count; ++i) {
        if (!headers->live[i]) continue;
        const char* k = headers->keys[i];
        if (!strcasecmp(k, "content-type")) hasType = 1;
        n += snprintf(r + n, cap - (size_t)n, "%s: %s\r\n", k, *(char**)(headers->vals + i * headers->vsize));
    }
    if (!hasType) n += snprintf(r + n, cap - (size_t)n, "Content-Type: text/plain; charset=utf-8\r\n");
    n += snprintf(r + n, cap - (size_t)n, "Content-Length: %zu\r\nConnection: close\r\n\r\n", bl);
    send((int)client, r, (size_t)n, 0);
    size_t sent = 0;
    while (sent < bl) {
        ssize_t k = send((int)client, body + sent, bl - sent, 0);
        if (k <= 0) break;
        sent += (size_t)k;
    }
    free(r);
    close((int)client);
}

#ifdef YEN_WITH_CURL
/* ---- HTTP client (libcurl, linked only when used) ---- */
#include <curl/curl.h>
typedef struct { char* data; size_t len, cap; } YenBuf;
static size_t yen_curl_write(char* p, size_t sz, size_t n, void* ud) {
    YenBuf* b = (YenBuf*)ud;
    size_t add = sz * n;
    if (b->len + add + 1 > b->cap) { b->cap = (b->len + add + 1) * 2; b->data = (char*)realloc(b->data, b->cap); }
    memcpy(b->data + b->len, p, add);
    b->len += add;
    b->data[b->len] = 0;
    return add;
}
static size_t yen_curl_header(char* p, size_t sz, size_t n, void* ud) {
    size_t total = sz * n;
    char* colon = memchr(p, ':', total);
    if (colon) {
        char key[256], val[4096];
        size_t kl = (size_t)(colon - p) < sizeof key - 1 ? (size_t)(colon - p) : sizeof key - 1;
        for (size_t i = 0; i < kl; ++i) key[i] = (char)tolower((unsigned char)p[i]);
        key[kl] = 0;
        char* v = colon + 1;
        char* e = p + total;
        while (v < e && *v == ' ') v++;
        while (e > v && (e[-1] == '\r' || e[-1] == '\n')) e--;
        size_t vl = (size_t)(e - v) < sizeof val - 1 ? (size_t)(e - v) : sizeof val - 1;
        memcpy(val, v, vl);
        val[vl] = 0;
        yen_map_set_str((YenMap*)ud, key, val);
    }
    return total;
}
void yen_http_request(const char* method, const char* url, YenMap* reqHeaders, const char* body, YenHttpResponse* out) {
    out->status = 0;
    out->headers = yen_map_new(sizeof(char*));
    YenBuf buf = {(char*)yen_xmalloc(1), 0, 1};
    buf.data[0] = 0;
    CURL* c = curl_easy_init();
    struct curl_slist* hl = NULL;
    if (!c) { out->body = yen_str_from_c(""); yen_raise_c("http: cannot initialize libcurl"); free(buf.data); return; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, yen_curl_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, yen_curl_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, out->headers);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    if (body && *body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    for (int64_t i = 0; reqHeaders && i < reqHeaders->count; ++i) {
        if (!reqHeaders->live[i]) continue;
        char line[4352];
        snprintf(line, sizeof line, "%s: %s", reqHeaders->keys[i], *(char**)(reqHeaders->vals + i * reqHeaders->vsize));
        hl = curl_slist_append(hl, line);
    }
    if (hl) curl_easy_setopt(c, CURLOPT_HTTPHEADER, hl);
    CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) {
        char msg[300];
        snprintf(msg, sizeof msg, "http: %s (%s)", curl_easy_strerror(rc), url);
        yen_raise_c(msg);
    } else {
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        out->status = code;
    }
    out->body = yen_strndup(buf.data, buf.len);
    free(buf.data);
    if (hl) curl_slist_free_all(hl);
    curl_easy_cleanup(c);
}
#endif
)YENRT";

/* Regular expressions use std::regex (ECMAScript syntax, as in the
   interpreter); this C++ part is compiled only for programs that use them. */
static const char* YEN_RUNTIME_REGEX_SOURCE = R"YENRX(
#include <regex>
#include <string>
#include <cstring>
#include <cstdint>
extern "C" {
char* yen_str_from_c(const char* s);
void* yen_array_new(int64_t elemSize, int64_t cap);
void* yen_array_push_slot(void* a, int64_t elemSize);

static bool yen_rx(const char* pat, std::regex& re) {
    try { re = std::regex(pat); return true; } catch (...) { return false; }
}
static void* yen_strings(const std::vector<std::string>& v) {
    void* a = yen_array_new(sizeof(char*), (int64_t)v.size());
    for (auto& s : v) *(char**)yen_array_push_slot(a, sizeof(char*)) = yen_str_from_c(s.c_str());
    return a;
}
int8_t yen_regex_match(const char* s, const char* pat) {
    std::regex re;
    return yen_rx(pat, re) && std::regex_match(s, re);
}
/* first match, or NULL */
char* yen_regex_search(const char* s, const char* pat) {
    std::regex re;
    std::cmatch m;
    if (!yen_rx(pat, re) || !std::regex_search(s, m, re)) return nullptr;
    return yen_str_from_c(m[0].str().c_str());
}
void* yen_regex_find_all(const char* s, const char* pat) {
    std::regex re;
    std::vector<std::string> out;
    if (yen_rx(pat, re)) {
        std::string str(s);
        for (std::sregex_iterator it(str.begin(), str.end(), re), end; it != end; ++it) out.push_back((*it)[0].str());
    }
    return yen_strings(out);
}
char* yen_regex_replace(const char* s, const char* pat, const char* repl) {
    std::regex re;
    if (!yen_rx(pat, re)) return yen_str_from_c(s);
    return yen_str_from_c(std::regex_replace(std::string(s), re, std::string(repl)).c_str());
}
void* yen_regex_split(const char* s, const char* pat) {
    std::regex re;
    std::vector<std::string> out;
    if (yen_rx(pat, re)) {
        std::string str(s);
        for (std::sregex_token_iterator it(str.begin(), str.end(), re, -1), end; it != end; ++it) out.push_back(it->str());
    }
    return yen_strings(out);
}
void* yen_regex_captures(const char* s, const char* pat) {
    std::regex re;
    std::cmatch m;
    std::vector<std::string> out;
    if (yen_rx(pat, re) && std::regex_search(s, m, re))
        for (size_t i = 0; i < m.size(); ++i) out.push_back(m[i].str());
    return yen_strings(out);
}
}
)YENRX";

#endif // YEN_RUNTIME_H

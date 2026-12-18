// YEN native runtime.
//
// This C source is embedded in yenc and compiled + linked into every native
// executable it produces. It provides the pieces the generated LLVM IR calls
// into: string helpers, growable arrays and panics. Keep it dependency-free
// (libc + libm only) so linking stays a single `cc` invocation.
#ifndef YEN_RUNTIME_H
#define YEN_RUNTIME_H

static const char* YEN_RUNTIME_SOURCE = R"YENRT(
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

/* -------------------------------------------------------------- strings */

static char* yen_strndup(const char* s, size_t n) {
    char* r = (char*)yen_xmalloc(n + 1);
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

char* yen_str_concat(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    char* r = (char*)yen_xmalloc(la + lb + 1);
    memcpy(r, a, la);
    memcpy(r + la, b, lb + 1);
    return r;
}

int64_t yen_str_len(const char* s) { return (int64_t)strlen(s); }
int64_t yen_str_cmp(const char* a, const char* b) { return (int64_t)strcmp(a, b); }

char* yen_i64_to_str(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%lld", (long long)v);
    return yen_strndup(buf, (size_t)n);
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
    char* r = (char*)yen_xmalloc(ls + count * lt - count * lf + 1);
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
    char* r = (char*)yen_xmalloc(ls * (size_t)n + 1);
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

/* --------------------------------------------------------------- arrays */

typedef struct {
    char* data;
    int64_t len;
    int64_t cap;
} YenArray;

YenArray* yen_array_new(int64_t elemSize, int64_t cap) {
    YenArray* a = (YenArray*)yen_xmalloc(sizeof(YenArray));
    if (cap < 4) cap = 4;
    a->data = (char*)yen_xmalloc((size_t)(elemSize * cap));
    a->len = 0;
    a->cap = cap;
    return a;
}

/* Reserves one slot at the end and returns its address. */
void* yen_array_push_slot(YenArray* a, int64_t elemSize) {
    if (a->len == a->cap) {
        int64_t ncap = a->cap * 2;
        char* nd = (char*)realloc(a->data, (size_t)(elemSize * ncap));
        if (!nd) yen_panic("out of memory", 0);
        a->data = nd;
        a->cap = ncap;
    }
    return a->data + elemSize * a->len++;
}

/* Removes the last slot and returns its address (valid until the next push). */
void* yen_array_pop_slot(YenArray* a, int64_t elemSize, int64_t line) {
    if (a->len == 0) yen_panic("pop() on an empty array", line);
    a->len--;
    return a->data + elemSize * a->len;
}

YenArray* yen_array_slice(YenArray* a, int64_t elemSize, int64_t start, int64_t end, int8_t hasEnd) {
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
    char* r = (char*)yen_xmalloc(total);
    char* w = r;
    for (int64_t i = 0; i < parts->len; i++) {
        if (i) { memcpy(w, sep, ls); w += ls; }
        size_t n = strlen(items[i]);
        memcpy(w, items[i], n); w += n;
    }
    *w = 0;
    return r;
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
    return buf;
}

char* yen_read_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return yen_strndup("", 0);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* r = (char*)yen_xmalloc((size_t)n + 1);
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
)YENRT";

#endif // YEN_RUNTIME_H

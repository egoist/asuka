#include "rt/json.h"
#include "rt/unicode.h"
#include "std/std.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(__ARM_NEON) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && !defined(__FILC__)
#include <arm_neon.h>
#define AK_JSON_NEON 1
#elif defined(__SSE2__) && !defined(__FILC__)
#include <emmintrin.h>
#define AK_JSON_SSE2 1
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#define AK_JSON_WASM 1
#endif

// ---- SIMD / SWAR scanning helpers ----

static inline void jcopy_small(char *d, const char *s, size_t n) {
	if (n >= 8) {
		uint64_t a, b;
		memcpy(&a, s, 8);
		memcpy(&b, s + n - 8, 8);
		memcpy(d, &a, 8);
		memcpy(d + n - 8, &b, 8);
	} else if (n >= 4) {
		uint32_t a, b;
		memcpy(&a, s, 4);
		memcpy(&b, s + n - 4, 4);
		memcpy(d, &a, 4);
		memcpy(d + n - 4, &b, 4);
	} else {
		for (size_t i = 0; i < n; i++) d[i] = s[i];
	}
}

#if defined(AK_JSON_NEON)
static inline uint64_t jneon_mask(uint8x16_t v) {
	uint8x8_t n = vshrn_n_u16(vreinterpretq_u16_u8(v), 4);
	return vget_lane_u64(vreinterpret_u64_u8(n), 0) & 0x1111111111111111ull;
}
#endif

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline uint64_t jswar_eq(uint64_t w, uint8_t b) {
	uint64_t x = w ^ (0x0101010101010101ull * b);
	return (x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull;
}
static inline uint64_t jswar_esc(uint64_t w) {
	return ((((w ^ 0x2222222222222222ull) - 0x0101010101010101ull) |
	         ((w ^ 0x5c5c5c5c5c5c5c5cull) - 0x0101010101010101ull) |
	         (w - 0x2020202020202020ull)) & ~w) & 0x8080808080808080ull;
}
#endif

// scan_str_end finds the first '"' or '\\' in [p, end), or returns end.
static inline const char *scan_str_end(const char *p, const char *end) {
#if defined(AK_JSON_NEON)
	const uint8x16_t qv = vdupq_n_u8('"');
	const uint8x16_t bv = vdupq_n_u8('\\');
	while (end - p >= 16) {
		uint8x16_t v = vld1q_u8((const uint8_t *)p);
		uint64_t m = jneon_mask(vorrq_u8(vceqq_u8(v, qv), vceqq_u8(v, bv)));
		if (m) return p + (__builtin_ctzll(m) >> 2);
		p += 16;
	}
#elif defined(AK_JSON_SSE2)
	const __m128i qv = _mm_set1_epi8('"');
	const __m128i bv = _mm_set1_epi8('\\');
	while (end - p >= 16) {
		__m128i v = _mm_loadu_si128((const __m128i *)p);
		int m = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(v, qv), _mm_cmpeq_epi8(v, bv)));
		if (m) return p + __builtin_ctz((unsigned)m);
		p += 16;
	}
#elif defined(AK_JSON_WASM)
	const v128_t qv = wasm_i8x16_splat('"');
	const v128_t bv = wasm_i8x16_splat('\\');
	while (end - p >= 16) {
		v128_t v = wasm_v128_load(p);
		int m = wasm_i8x16_bitmask(wasm_v128_or(wasm_i8x16_eq(v, qv), wasm_i8x16_eq(v, bv)));
		if (m) return p + __builtin_ctz((unsigned)m);
		p += 16;
	}
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	while (end - p >= 8) {
		uint64_t w;
		memcpy(&w, p, 8);
		uint64_t m = jswar_eq(w, '"') | jswar_eq(w, '\\');
		if (m) return p + (__builtin_ctzll(m) >> 3);
		p += 8;
	}
#endif
	while (p < end && *p != '"' && *p != '\\') p++;
	return p;
}

// find_escape returns the index of the first byte in s[from..n) that
// JSON string emission must escape ('"', '\\', or < 0x20), or n if none.
static inline size_t find_escape(const char *s, size_t from, size_t n) {
	size_t i = from;
#if defined(AK_JSON_NEON)
	const uint8x16_t sp = vdupq_n_u8(0x20);
	const uint8x16_t qv = vdupq_n_u8('"');
	const uint8x16_t bv = vdupq_n_u8('\\');
	while (n - i >= 16) {
		uint8x16_t v = vld1q_u8((const uint8_t *)(s + i));
		uint8x16_t hit = vorrq_u8(vcltq_u8(v, sp), vorrq_u8(vceqq_u8(v, qv), vceqq_u8(v, bv)));
		uint64_t m = jneon_mask(hit);
		if (AK_UNLIKELY(m != 0)) return i + (size_t)(__builtin_ctzll(m) >> 2);
		i += 16;
	}
#elif defined(AK_JSON_SSE2)
	const __m128i bias = _mm_set1_epi8((char)0x80);
	const __m128i lim = _mm_set1_epi8((char)(0x20 ^ 0x80));
	const __m128i qv = _mm_set1_epi8('"');
	const __m128i bv = _mm_set1_epi8('\\');
	while (n - i >= 16) {
		__m128i v = _mm_loadu_si128((const __m128i *)(s + i));
		__m128i ctl = _mm_cmplt_epi8(_mm_xor_si128(v, bias), lim);
		__m128i hit = _mm_or_si128(ctl, _mm_or_si128(_mm_cmpeq_epi8(v, qv), _mm_cmpeq_epi8(v, bv)));
		int m = _mm_movemask_epi8(hit);
		if (AK_UNLIKELY(m != 0)) return i + (size_t)__builtin_ctz((unsigned)m);
		i += 16;
	}
#elif defined(AK_JSON_WASM)
	const v128_t sp = wasm_u8x16_splat(0x20);
	const v128_t qv = wasm_i8x16_splat('"');
	const v128_t bv = wasm_i8x16_splat('\\');
	while (n - i >= 16) {
		v128_t v = wasm_v128_load(s + i);
		v128_t hit = wasm_v128_or(wasm_u8x16_lt(v, sp), wasm_v128_or(wasm_i8x16_eq(v, qv), wasm_i8x16_eq(v, bv)));
		int m = wasm_i8x16_bitmask(hit);
		if (AK_UNLIKELY(m != 0)) return i + (size_t)__builtin_ctz((unsigned)m);
		i += 16;
	}
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	while (n - i >= 8) {
		uint64_t w;
		memcpy(&w, s + i, 8);
		uint64_t m = jswar_esc(w);
		if (AK_UNLIKELY(m != 0)) return i + (size_t)(__builtin_ctzll(m) >> 3);
		i += 8;
	}
#endif
	for (; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (AK_UNLIKELY(c < 0x20 || c == '"' || c == '\\')) return i;
	}
	return n;
}

// ---- Per-shape field metadata cache (stack-resident, 0 heap allocs) ----

#define JSHAPE_MAX_FIELDS 32
#define JSHAPE_BITS 3
#define JSHAPE_SLOTS (1u << JSHAPE_BITS)

typedef struct {
	const char *name;
	const char *fd;
	uint32_t nlen;
	bool plain;
} jfield_info;

typedef struct {
	const ak_shape *shape;
	jfield_info f[JSHAPE_MAX_FIELDS];
} jshape_entry;

static inline const char *kind_default_desc(uint8_t k) {
	return k == AK_K_INT ? "i" : k == AK_K_FLOAT ? "f" : k == AK_K_BOOL ? "b" : "s";
}

static inline uint32_t jshape_slot(const ak_shape *s) {
	return ((uint32_t)((uintptr_t)s >> 3) * 2654435761u) >> (32 - JSHAPE_BITS);
}

static AK_NOINLINE const jshape_entry *jshape_fill(jshape_entry *e, const ak_shape *s) {
	e->shape = s;
	for (uint16_t i = 0; i < s->nfields; i++) {
		const char *nm = s->names[i];
		if (!nm) {
			e->f[i] = (jfield_info){"", "", 0, true};
			continue;
		}
		size_t nl = strlen(nm);
		const char *d = nm + nl + 1;
		e->f[i] = (jfield_info){
			.name = nm,
			.fd = *d ? d : kind_default_desc(s->kinds[i]),
			.nlen = (uint32_t)nl,
			.plain = find_escape(nm, 0, nl) == nl,
		};
	}
	return e;
}

static inline const jshape_entry *jshape_get(jshape_entry *cache, const ak_shape *s) {
	if (AK_UNLIKELY(!s->names || s->nfields > JSHAPE_MAX_FIELDS)) return NULL;
	jshape_entry *e = &cache[jshape_slot(s)];
	if (AK_LIKELY(e->shape == s)) return e;
	return jshape_fill(e, s);
}

// ---- Descriptors ----

static ak_kind desc_kind(const char *p) {
	switch (*p) {
	case 'i':
	case 'n':
	case 'e':
	case 'r':
		return AK_K_INT;
	case 'f':
		return AK_K_FLOAT;
	case 'b':
		return AK_K_BOOL;
	default:
		return AK_K_REF;
	}
}

// desc_end is the end of the descriptor at p.
static const char *desc_end(const char *p) {
	for (;;) {
		switch (*p) {
		case '?':
		case '[':
		case '{':
		case '<':
			p++;
			continue;
		case 'S':
		case 'E':
		case 'J':
		case 'e': {
			const char *q = strchr(p, ';');
			return q ? q + 1 : p + strlen(p);
		}
		case 'm':
			return desc_end(desc_end(p + 1));
		case 'n':
			return p[1] ? p + 2 : p + 1;  // n and a sized integer type's code
		case '\0':
			return p;
		default:
			return p + 1;
		}
	}
}

static size_t name_len(const char *p) {
	const char *q = strchr(p + 1, ';');
	return q ? (size_t)(q - p - 1) : strlen(p + 1);
}

// ---- Parsing ----

typedef struct {
	const char *s, *end;
	const ak_json_types *t;
	int depth;  // arrays and objects open, up to AK_JSON_MAX_DEPTH
	const char *jdesc;       // the json.Value descriptor last looked up,
	const ak_shape *jshape;  // and its shape
	ak_pieces pieces;        // slab allocator for decoded short strings
	jshape_entry *shapes;    // stack-allocated per-decode shape cache
	bool failed;
	char msg[200];
	void *err;  // what a type's own fromJSON threw: the decode's error
} parser;

static void pos_of(const char *s, const char *end, const char *at, int *line, int *col) {
	*line = 1;
	*col = 1;
	for (const char *c = s; c < at && c < end; c++) {
		if (*c == '\n') {
			(*line)++;
			*col = 1;
		} else {
			(*col)++;
		}
	}
}

static AK_NOINLINE void fail(parser *ps, const char *fmt, const char *what) {
	if (ps->failed) return;
	ps->failed = true;
	snprintf(ps->msg, sizeof ps->msg, fmt, what);
}

static inline void ws(parser *ps) {
	const char *p = ps->s, *end = ps->end;
	if (AK_LIKELY(p < end && (unsigned char)*p > ' ')) return;
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
	ps->s = p;
}

static inline bool eat(parser *ps, char c) {
	if (AK_LIKELY(ps->s < ps->end && *ps->s == c)) {
		ps->s++;
		return true;
	}
	return false;
}

static inline bool lit4(parser *ps, const char w[4]) {
	if (ps->end - ps->s >= 4 && memcmp(ps->s, w, 4) == 0) {
		ps->s += 4;
		return true;
	}
	return false;
}

static inline bool lit5(parser *ps, const char w[5]) {
	if (ps->end - ps->s >= 5 && memcmp(ps->s, w, 5) == 0) {
		ps->s += 5;
		return true;
	}
	return false;
}

static bool lit(parser *ps, const char *w) {
	size_t n = strlen(w);
	if ((size_t)(ps->end - ps->s) >= n && memcmp(ps->s, w, n) == 0) {
		ps->s += n;
		return true;
	}
	return false;
}

// null_next reports whether the value at ps is null, without reading it.
static inline bool null_next(const parser *ps) {
	const char *p = ps->s;
	return ps->end - p >= 4 && memcmp(p, "null", 4) == 0 && (ps->end - p == 4 || !((p[4] >= 'a' && p[4] <= 'z') || (p[4] >= '0' && p[4] <= '9')));
}

static void put_utf8(ak_strb *b, uint32_t c) {
	char t[4];
	size_t n;
	if (c < 0x80) {
		t[0] = (char)c;
		n = 1;
	} else if (c < 0x800) {
		t[0] = (char)(0xc0 | c >> 6);
		t[1] = (char)(0x80 | (c & 0x3f));
		n = 2;
	} else if (c < 0x10000) {
		t[0] = (char)(0xe0 | c >> 12);
		t[1] = (char)(0x80 | (c >> 6 & 0x3f));
		t[2] = (char)(0x80 | (c & 0x3f));
		n = 3;
	} else {
		t[0] = (char)(0xf0 | c >> 18);
		t[1] = (char)(0x80 | (c >> 12 & 0x3f));
		t[2] = (char)(0x80 | (c >> 6 & 0x3f));
		t[3] = (char)(0x80 | (c & 0x3f));
		n = 4;
	}
	ak_strb_cstr(b, t, n);
}

static int hexv(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static uint32_t hex4(parser *ps) {
	if (ps->end - ps->s < 4) {
		fail(ps, "a short \\u escape%s", "");
		return 0;
	}
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		int h = hexv(ps->s[i]);
		if (h < 0) {
			fail(ps, "a bad \\u escape%s", "");
			return 0;
		}
		v = v << 4 | (uint32_t)h;
	}
	ps->s += 4;
	return v;
}

// str reads a JSON string (after its opening quote is checked).
static ak_str *str_escaped(parser *ps, const char *start) {
	ak_strb b = {0};
	ak_strb_cstr(&b, start, (size_t)(ps->s - start));
	while (ps->s < ps->end && *ps->s != '"') {
		const char *p = scan_str_end(ps->s, ps->end);
		if (p > ps->s) {
			ak_strb_cstr(&b, ps->s, (size_t)(p - ps->s));
			ps->s = p;
		}
		if (ps->s >= ps->end || *ps->s == '"') break;
		ps->s++;  // skip '\\'
		if (ps->s >= ps->end) break;
		char c = *ps->s++;
		switch (c) {
		case '"': ak_strb_char(&b, '"'); break;
		case '\\': ak_strb_char(&b, '\\'); break;
		case '/': ak_strb_char(&b, '/'); break;
		case 'b': ak_strb_char(&b, '\b'); break;
		case 'f': ak_strb_char(&b, '\f'); break;
		case 'n': ak_strb_char(&b, '\n'); break;
		case 'r': ak_strb_char(&b, '\r'); break;
		case 't': ak_strb_char(&b, '\t'); break;
		case 'u': {
			uint32_t u = hex4(ps);
			if (u >= 0xd800 && u < 0xe000) {
				uint32_t lo = 0;
				if (u < 0xdc00 && ps->end - ps->s >= 6 && ps->s[0] == '\\' && ps->s[1] == 'u') {
					ps->s += 2;
					lo = hex4(ps);
					if (!ps->failed && (lo < 0xdc00 || lo >= 0xe000)) ps->s -= 6;
				}
				u = lo >= 0xdc00 && lo < 0xe000 ? 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00) : 0xfffd;
			}
			put_utf8(&b, u);
			break;
		}
		default:
			fail(ps, "a bad escape%s", "");
		}
	}
	if (ps->s >= ps->end) fail(ps, "a string that doesn't end%s", "");
	else ps->s++;
	if (ps->failed) {
		ak_buf_free(&b.b);
		return NULL;
	}
	return ak_strb_finish(&b);
}

static inline ak_str *str(parser *ps) {
	if (AK_UNLIKELY(ps->s >= ps->end || *ps->s != '"')) {
		fail(ps, "expected a string%s", "");
		return NULL;
	}
	const char *start = ++ps->s;
	const char *p = scan_str_end(start, ps->end);
	ps->s = p;
	if (AK_LIKELY(p < ps->end && *p == '"')) {
		ps->s = p + 1;
		return ak_piece(&ps->pieces, start, (size_t)(p - start));
	}
	return str_escaped(ps, start);
}

// skip_str skips a JSON string without allocating when it has no escapes.
static bool skip_str(parser *ps) {
	if (AK_UNLIKELY(ps->s >= ps->end || *ps->s != '"')) {
		fail(ps, "expected a string%s", "");
		return false;
	}
	const char *start = ++ps->s;
	const char *p = scan_str_end(start, ps->end);
	ps->s = p;
	if (AK_LIKELY(p < ps->end && *p == '"')) {
		ps->s = p + 1;
		return true;
	}
	ak_str *s = str_escaped(ps, start);
	ak_release(s);
	return !ps->failed;
}

// enter opens an array or an object, one level deeper; false, failing,
// past AK_JSON_MAX_DEPTH (the parser recurses: a stack's worth of
// nesting would overflow it).
static bool enter(parser *ps) {
	if (ps->depth >= AK_JSON_MAX_DEPTH) {
		fail(ps, "nested too deeply%s", "");
		return false;
	}
	ps->depth++;
	return true;
}

static bool skip_value(parser *ps);
static bool skip_nested(parser *ps, char c);

static bool skip_value(parser *ps) {
	ws(ps);
	if (ps->s >= ps->end) {
		fail(ps, "expected a value%s", "");
		return false;
	}
	char c = *ps->s;
	if (c == '"') return skip_str(ps);
	if (c == '{' || c == '[') {
		if (!enter(ps)) return false;
		bool ok = skip_nested(ps, c);
		ps->depth--;
		return ok;
	}
	if (lit4(ps, "true") || lit5(ps, "false") || lit4(ps, "null")) return true;
	const char *st = ps->s;
	while (ps->s < ps->end && ((*ps->s >= '0' && *ps->s <= '9') || *ps->s == '.' || *ps->s == '-' || *ps->s == '+' || *ps->s == 'e' || *ps->s == 'E')) ps->s++;
	if (ps->s == st) {
		fail(ps, "unexpected '%.1s'", st);
		return false;
	}
	return true;
}

// skip_nested skips an array's or an object's items, at its bracket c.
static bool skip_nested(parser *ps, char c) {
	char close = c == '{' ? '}' : ']';
	ps->s++;
	ws(ps);
	if (eat(ps, close)) return true;
	for (;;) {
		if (c == '{') {
			ws(ps);
			if (!skip_str(ps)) return false;
			ws(ps);
			if (!eat(ps, ':')) {
				fail(ps, "expected ':'%s", "");
				return false;
			}
		}
		if (!skip_value(ps)) return false;
		ws(ps);
		if (eat(ps, ',')) continue;
		if (eat(ps, close)) return true;
		fail(ps, "expected ',' or a closing bracket%s", "");
		return false;
	}
}

static ak_val value(parser *ps, const char *d);

// own_json reads a value of a type with its own JSON (shape s): what its
// fromJSON takes (s->jdesc), made one by it. What fromJSON throws is the
// decode's error.
static ak_val own_json(parser *ps, const ak_shape *s) {
	ak_val j = value(ps, s->jdesc);
	if (ps->failed) return (ak_val){0};
	ak_val v = ak_shape_call(s, AK_HOOK_FROMJSON, &j, 1);
	ak_release_val(j, desc_kind(s->jdesc));
	if (ak_error_pending()) {
		ps->err = ak_error_take();
		fail(ps, "%s", s->name);
		return (ak_val){0};
	}
	return v;
}

// json_bigint reads std/bigint's BigInt (of shape s): an integer of any
// size, or a string of one (as APIs send what a double can't hold).
static ak_val json_bigint(parser *ps, const ak_shape *s) {
	ws(ps);
	ak_str *q = NULL;
	const char *st = ps->s, *end;
	if (ps->s < ps->end && *ps->s == '"') {
		q = str(ps);
		if (!q) return (ak_val){0};
		st = q->data;
		end = q->data + q->len;
	} else {
		if (ps->s < ps->end && *ps->s == '-') ps->s++;
		while (ps->s < ps->end && *ps->s >= '0' && *ps->s <= '9') ps->s++;
		end = ps->s;
	}
	const char *p = st < end && *st == '-' ? st + 1 : st;
	bool ok = p < end && (p[0] != '0' || end - p == 1 || q);
	for (const char *c = p; ok && c < end; c++) ok = *c >= '0' && *c <= '9';
	if (!q && ok && ps->s < ps->end && (*ps->s == '.' || *ps->s == 'e' || *ps->s == 'E')) ok = false;
	ak_bytes *b = ok ? ak_link_bigint->read(st, (size_t)(end - st)) : NULL;
	ak_release(q);
	if (!b) {
		if (ak_error_pending()) {
			void *err = ak_error_take();
			fail(ps, "%s", ak_error_message(err)->data);
			ak_release(err);
		} else {
			fail(ps, "expected an integer%s", "");
		}
		return (ak_val){0};
	}
	ak_struct *v = ak_struct_new(s);
	v->f[0].p = b;
	return (ak_val){.p = v};
}

// number reads a number, whole; with iv (an int's), an integral one is
// read as an integer too, which must be in int's range.
static bool number(parser *ps, double *out, bool *integral, int64_t *iv) {
	ws(ps);
	if (ps->t && ps->t->nonfinite && !iv) {
		if (lit(ps, "NaN")) return *out = NAN, *integral = false, true;
		if (lit(ps, "Infinity")) return *out = INFINITY, *integral = false, true;
		if (lit(ps, "-Infinity")) return *out = -INFINITY, *integral = false, true;
	}
	const char *st = ps->s;
	if (ps->s < ps->end && *ps->s == '-') ps->s++;
	while (ps->s < ps->end && ((*ps->s >= '0' && *ps->s <= '9') || *ps->s == '.' || *ps->s == 'e' || *ps->s == 'E' || *ps->s == '+' || *ps->s == '-')) ps->s++;
	if (ps->s == st) {
		fail(ps, "expected a number%s", "");
		return false;
	}
	// The whole number, NUL-terminated for strtod: on the stack, or (one
	// longer than any a program writes) on the heap.
	char small[64];
	size_t n = (size_t)(ps->s - st);
	char *buf = n < sizeof small ? small : ak_alloc(n + 1);
	memcpy(buf, st, n);
	buf[n] = 0;
	*integral = !strpbrk(buf, ".eE");
	char *e;
	bool ok = true;
	if (*integral && iv) {
		errno = 0;
		*iv = strtoll(buf, &e, 10);
		if (e != buf + n) ok = false, fail(ps, "a bad number%s", "");
		else if (errno == ERANGE) ok = false, fail(ps, "an integer out of range%s", "");
	}
	*out = strtod(buf, &e);
	if (ok && e != buf + n) ok = false, fail(ps, "a bad number%s", "");
	else if (ok && isinf(*out)) ok = false, fail(ps, "a number out of range%s", "");
	if (buf != small) ak_free(buf);
	return ok;
}

static inline bool is_num_tail(char c) {
	return c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-';
}

// read_int: fast direct integer decode without buffer copy, strtoll or
// strtod; falls back to number() for floats-that-are-whole, exponents,
// overflow, or malformed inputs.
static inline bool read_int(parser *ps, int64_t *out) {
	ws(ps);
	const char *st = ps->s, *p = st, *end = ps->end;
	if (AK_UNLIKELY(p >= end)) {
		fail(ps, "expected a number%s", "");
		return false;
	}
	bool neg = (*p == '-');
	if (neg) p++;
	if (AK_UNLIKELY(p >= end || (unsigned)(uint8_t)(*p - '0') > 9)) {
		double f;
		bool integral;
		return number(ps, &f, &integral, out);
	}
	uint64_t u = (uint64_t)(uint8_t)(*p++ - '0');
	while (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
		uint64_t d = (uint64_t)(uint8_t)(*p - '0');
		if (AK_UNLIKELY(u > (UINT64_MAX - d) / 10)) goto slow;
		u = u * 10 + d;
		p++;
	}
	if (AK_LIKELY(p >= end || !is_num_tail(*p))) {
		if (AK_UNLIKELY(u > (uint64_t)INT64_MAX + (uint64_t)neg)) {
			ps->s = p;
			fail(ps, "an integer out of range%s", "");
			return false;
		}
		ps->s = p;
		*out = neg ? (int64_t)(0 - u) : (int64_t)u;
		return true;
	}
slow:;
	double f;
	bool integral;
	int64_t iv = 0;
	if (!number(ps, &f, &integral, &iv)) return false;
	if (!integral) {
		if (f != floor(f)) {
			fail(ps, "expected an integer%s", "");
			return false;
		}
		if (!(f >= -0x1p63 && f < 0x1p63)) {
			fail(ps, "an integer out of range%s", "");
			return false;
		}
		iv = (int64_t)f;
	}
	*out = iv;
	return true;
}

// read_float: fast inline Clinger + Eisel-Lemire decimal float parser;
// falls back to number() (strtod) on >19 significant digits, halfway
// cases, subnormals, nonfinite literals, or syntax errors.
static inline bool read_float(parser *ps, double *out) {
	ws(ps);
	const char *p = ps->s, *end = ps->end;
	if (AK_UNLIKELY(p >= end)) {
		fail(ps, "expected a number%s", "");
		return false;
	}
	bool neg = (*p == '-');
	if (neg) p++;
	if (AK_UNLIKELY(p >= end || (unsigned)(uint8_t)(*p - '0') > 9)) {
		bool integral;
		return number(ps, out, &integral, NULL);
	}
	uint64_t m = 0;
	int nd = 0, e10 = 0;
	while (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
		unsigned d = (unsigned)(uint8_t)(*p - '0');
		if (m || d) {
			if (AK_UNLIKELY(++nd > 19)) goto slow;
			m = m * 10 + d;
		}
		p++;
	}
	if (p < end && *p == '.') {
		p++;
		const char *fs = p;
		while (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
			unsigned d = (unsigned)(uint8_t)(*p - '0');
			if (m || d) {
				if (AK_UNLIKELY(++nd > 19)) goto slow;
				m = m * 10 + d;
			}
			if (AK_UNLIKELY(--e10 < -100000)) goto slow;
			p++;
		}
		if (AK_UNLIKELY(p == fs)) goto slow;
	}
	if (AK_UNLIKELY(p < end && (*p == 'e' || *p == 'E'))) {
		p++;
		bool eneg = false;
		if (p < end && (*p == '+' || *p == '-')) eneg = (*p++ == '-');
		const char *es = p;
		int x = 0;
		while (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
			if (x < 10000) x = x * 10 + (*p - '0');
			p++;
		}
		if (AK_UNLIKELY(p == es)) goto slow;
		e10 += eneg ? -x : x;
	}
	if (AK_UNLIKELY(p < end && is_num_tail(*p))) goto slow;
	if (m == 0) {
		ps->s = p;
		*out = neg ? -0.0 : 0.0;
		return true;
	}
	if (m < (1ull << 53) && e10 >= -22 && e10 <= 22) {
		static const double pow10[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
		                               1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
		double v = (double)m;
		v = e10 < 0 ? v / pow10[-e10] : v * pow10[e10];
		ps->s = p;
		*out = neg ? -v : v;
		return true;
	}
	if (ak_eisel_lemire(m, e10, neg, out)) {
		ps->s = p;
		return true;
	}
slow:;
	bool integral;
	return number(ps, out, &integral, NULL);
}

// sized reads an integer of a sized type (its code t): an integer's
// digits, or a number with a fraction or an exponent that's a whole
// number, in the type's range.
static ak_val sized(parser *ps, int t) {
	ws(ps);
	const char *st = ps->s;
	if (ps->s < ps->end && *ps->s == '-') ps->s++;
	while (ps->s < ps->end && ((*ps->s >= '0' && *ps->s <= '9') || *ps->s == '.' || *ps->s == 'e' || *ps->s == 'E' || *ps->s == '+' || *ps->s == '-')) ps->s++;
	size_t n = (size_t)(ps->s - st);
	if (!n) {
		fail(ps, "expected a number%s", "");
		return (ak_val){0};
	}
	int64_t v = 0;
	if (!memchr(st, '.', n) && !memchr(st, 'e', n) && !memchr(st, 'E', n)) {
		if (!ak_int_parse(st, n, 10, t, &v)) fail(ps, "an integer out of %s's range", ak_int_names[t & 7]);
		return (ak_val){.i = v};
	}
	ps->s = st;
	double f;
	bool integral;
	if (!number(ps, &f, &integral, NULL)) return (ak_val){0};
	if (f != floor(f)) {
		fail(ps, "expected an integer%s", "");
	} else if (t == AK_U64) {
		if (f >= 0 && f < 0x1p64) v = (int64_t)(uint64_t)f;
		else fail(ps, "an integer out of %s's range", ak_int_names[t & 7]);
	} else if (!(f >= -0x1p63 && f < 0x1p63) || !ak_int_fits((int64_t)f, AK_I64, t)) {
		fail(ps, "an integer out of %s's range", ak_int_names[t & 7]);
	} else {
		v = (int64_t)f;
	}
	return (ak_val){.i = v};
}

// zero_field starts a field the JSON leaves out, of descriptor fd: none,
// a scalar's zero, an empty string or collection; false for one it can't
// leave out (a struct, an enum, bytes).
static ak_enum *json_null(parser *ps, const char *d);

static bool zero_field(parser *ps, const char *fd, ak_val *out) {
	if (fd[0] == '?' || desc_kind(fd) != AK_K_REF) return true;  // none, or a zero scalar
	if (fd[0] == 'J') {
		// A json.Value left out: null.
		ak_enum *n = json_null(ps, fd);
		out->p = n;
		return n != NULL;
	}
	if (fd[0] == 's') out->p = ak_str_empty();
	else if (fd[0] == '[') out->p = ak_arr_new(ak_desc_arr_kind(fd + 1, desc_kind(fd + 1)), NULL, 0);
	else if (fd[0] == '{') out->p = ak_map_new(AK_K_REF, true, desc_kind(fd + 1), NULL);
	else if (fd[0] == '<') out->p = ak_set_new(desc_kind(fd + 1), fd[1] == 's');
	else return false;
	return true;
}

// snake_eq is whether the n bytes at k, a key written in snake_case
// (or kebab-case) as most web APIs write them, name the field name:
// each word of the key, its first letter in either case, is the name's
// next (html_url reads into htmlUrl and htmlURL, created_at_i into
// createdAtI). The key has an underscore or a dash, so a key that's
// the name in another case alone (ID, Title) names no field.
static bool snake_eq(const char *name, const char *k, size_t n) {
	bool sep = false;
	size_t i = 0, j = 0;
	for (; j < n; j++)
		if (k[j] == '_' || k[j] == '-') sep = true;
	if (!sep) return false;
	for (j = 0; j < n; j++) {
		char c = k[j];
		if (c == '_' || c == '-') continue;
		char p = name[i];
		if (p == 0) return false;
		if (p >= 'A' && p <= 'Z') p = (char)(p - 'A' + 'a');
		if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
		if (p != c) return false;
		i++;
	}
	return name[i] == 0;
}

// field_named is the field of s named by the n bytes at k, -1 when it
// has none: the one after the last (hint) first, as an object's keys
// usually come in its fields' order, then each. A key that's no
// field's name may be one in snake_case (snake_eq): *loose says so.
static int field_named(const ak_shape *s, const jshape_entry *se, const char *k, size_t n, int hint, bool *loose, const char **fd_out) {
	*loose = false;
	if (AK_LIKELY(se != NULL)) {
		int nf = (int)s->nfields;
		if (hint < nf) {
			const jfield_info *fi = &se->f[hint];
			if (AK_LIKELY(fi->nlen == n && memcmp(fi->name, k, n) == 0)) {
				*fd_out = fi->fd;
				return hint;
			}
		}
		for (int i = 0; i < nf; i++) {
			if (i == hint) continue;
			const jfield_info *fi = &se->f[i];
			if (fi->nlen == n && memcmp(fi->name, k, n) == 0) {
				*fd_out = fi->fd;
				return i;
			}
		}
		for (int i = 0; i < nf; i++) {
			const jfield_info *fi = &se->f[i];
			if (fi->name[0] && snake_eq(fi->name, k, n)) {
				*loose = true;
				*fd_out = fi->fd;
				return i;
			}
		}
		return -1;
	}
	if (!s->names) return -1;
	extern const char *ak_json_field_desc(const ak_shape *s, int i);
	for (int j = 0; j < s->nfields; j++) {
		int i = (hint + j) % s->nfields;
		const char *name = s->names[i];
		if (name && strncmp(name, k, n) == 0 && name[n] == 0) {
			*fd_out = ak_json_field_desc(s, i);
			return i;
		}
	}
	for (int i = 0; i < s->nfields; i++) {
		if (s->names[i] && snake_eq(s->names[i], k, n)) {
			*loose = true;
			*fd_out = ak_json_field_desc(s, i);
			return i;
		}
	}
	return -1;
}

// key_field reads an object's key, a string, and is the field of s it
// names (-1: none): without making the string when it has no escapes.
static inline int key_field(parser *ps, const ak_shape *s, const jshape_entry *se, int hint, bool *loose, const char **fd_out) {
	*loose = false;
	if (AK_LIKELY(ps->s < ps->end && *ps->s == '"')) {
		const char *k = ps->s + 1;
		const char *e = scan_str_end(k, ps->end);
		if (AK_LIKELY(e < ps->end && *e == '"')) {
			ps->s = e + 1;
			return field_named(s, se, k, (size_t)(e - k), hint, loose, fd_out);
		}
	}
	ak_str *k = str(ps);
	if (ps->failed) {
		ak_release(k);
		return -1;
	}
	int i = field_named(s, se, k->data, k->len, hint, loose, fd_out);
	ak_release(k);
	return i;
}

static ak_val object_struct(parser *ps, const ak_shape *s, const char *d) {
	AK_UNUSED(d);
	ak_struct *o = ak_struct_new(s);
	// Which fields the object set (1; 2 by their own name, which a
	// snake_case key doesn't replace): on the stack for most structs.
	uint8_t few[64];
	uint8_t *set = s->nfields <= 64 ? few : ak_alloc(s->nfields);
	memset(set, 0, s->nfields);
	uint32_t nset = 0;
	int next = 0;
	ws(ps);
	if (AK_UNLIKELY(!eat(ps, '{'))) {
		fail(ps, "expected an object for %s", s->name);
		goto done;
	}
	ws(ps);
	if (eat(ps, '}')) goto check;
	for (;;) {
		ws(ps);
		bool loose;
		const char *fd = NULL;
		// Refresh on every key: decoding a nested struct may evict s's slot.
		const jshape_entry *se = jshape_get(ps->shapes, s);
		int idx = key_field(ps, s, se, next, &loose, &fd);
		if (AK_UNLIKELY(ps->failed)) goto done;
		ws(ps);
		if (AK_UNLIKELY(!eat(ps, ':'))) {
			fail(ps, "expected ':'%s", "");
			goto done;
		}
		if (idx >= 0 && !loose) next = idx + 1 < s->nfields ? idx + 1 : 0;
		ws(ps);
		if (idx >= 0 && fd[0] != '?' && AK_UNLIKELY(ps->s < ps->end && *ps->s == 'n') && null_next(ps)) {
			// null for a field that isn't optional: as if the object didn't
			// have it (an API's "text": null), empty unless a key sets it.
			idx = -1;
		}
		if (AK_UNLIKELY(idx < 0 || (loose && set[idx] == 2))) {
			if (!skip_value(ps)) goto done;  // a field it doesn't have
		} else {
			ak_val v = value(ps, fd);
			if (AK_UNLIKELY(ps->failed)) goto done;
			if (AK_UNLIKELY(set[idx])) ak_release_val(o->f[idx], (ak_kind)s->kinds[idx]);
			else nset++;
			o->f[idx] = v;
			set[idx] = loose ? 1 : 2;
		}
		ws(ps);
		if (eat(ps, ',')) continue;
		if (AK_LIKELY(eat(ps, '}'))) break;
		fail(ps, "expected ',' or '}'%s", "");
		goto done;
	}
check:
	if (AK_UNLIKELY(nset < s->nfields)) {
		extern const char *ak_json_field_desc(const ak_shape *s, int i);
		const jshape_entry *se = jshape_get(ps->shapes, s);
		for (uint16_t i = 0; i < s->nfields; i++) {
			if (set[i]) continue;
			const char *fd = se ? se->f[i].fd : ak_json_field_desc(s, i);
			if (!zero_field(ps, fd, &o->f[i])) {
				fail(ps, "a missing field %s", s->names[i]);
				goto done;
			}
		}
	}
done:
	if (set != few) ak_free(set);
	if (AK_UNLIKELY(ps->failed)) {
		ak_release(o);
		return (ak_val){0};
	}
	return (ak_val){.p = o};
}

// ---- json.Value: any JSON ----
//
// J<name>; is std/json's Value, an enum whose cases are null, bool, int,
// float, string, array and object: the document as it is, whatever its
// shape. Its cases are found by their names' first letters, which differ.

static int json_case(const ak_shape *s, char first) {
	for (uint16_t c = 0; c < s->ncases; c++)
		if (s->cases[c].name[0] == first) return c;
	return -1;
}

static const ak_shape *json_shape(parser *ps, const char *d) {
	if (ps->jdesc == d) return ps->jshape;
	const ak_shape *s = ps->t && ps->t->shape ? ps->t->shape(ps->t->ctx, d + 1, name_len(d)) : NULL;
	if (!s || json_case(s, 'n') < 0) {
		fail(ps, "no type %s", d + 1);
		return NULL;
	}
	ps->jdesc = d, ps->jshape = s;
	return s;
}

static ak_enum *json_null(parser *ps, const char *d) {
	const ak_shape *s = json_shape(ps, d);
	return s ? ak_enum_new(s, (uint16_t)json_case(s, 'n')) : NULL;
}

static ak_enum *json_case_new(const ak_shape *s, char first, ak_val v) {
	ak_enum *e = ak_enum_new_raw(s, (uint16_t)json_case(s, first));
	e->f[0] = v;
	return e;
}

// json_int reads the digits from st to end as an int, when they fit.
static bool json_int(const char *st, const char *end, int64_t *out) {
	bool neg = st < end && *st == '-';
	if (neg) st++;
	if (st == end) return false;
	uint64_t v = 0, limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
	for (; st < end; st++) {
		if (*st < '0' || *st > '9') return false;
		uint64_t dgt = (uint64_t)(*st - '0');
		if (v > (limit - dgt) / 10) return false;
		v = v * 10 + dgt;
	}
	*out = neg ? (int64_t)(0 - v) : (int64_t)v;
	return true;
}

static ak_val value(parser *ps, const char *d);

static ak_val json_any(parser *ps, const char *d) {
	const ak_shape *s = json_shape(ps, d);
	if (!s) return (ak_val){0};
	char c = *ps->s;
	switch (c) {
	case 'n':
		if (lit4(ps, "null")) return (ak_val){.p = ak_enum_new(s, (uint16_t)json_case(s, 'n'))};
		break;
	case 't':
	case 'f':
		if (lit4(ps, "true")) return (ak_val){.p = json_case_new(s, 'b', (ak_val){.i = 1})};
		if (lit5(ps, "false")) return (ak_val){.p = json_case_new(s, 'b', (ak_val){.i = 0})};
		break;
	case '"': {
		ak_str *str_ = str(ps);
		if (!str_) return (ak_val){0};
		return (ak_val){.p = json_case_new(s, 's', (ak_val){.p = str_})};
	}
	case '[': {
		ps->s++;
		ak_arr *a = ak_arr_new(AK_K_REF, s, 0);
		ws(ps);
		if (!eat(ps, ']')) {
			for (;;) {
				ak_val v = value(ps, d);
				if (ps->failed) {
					ak_release(a);
					return (ak_val){0};
				}
				ak_arr_push(&a, v);
				ws(ps);
				if (eat(ps, ',')) continue;
				if (eat(ps, ']')) break;
				fail(ps, "expected ',' or ']'%s", "");
				ak_release(a);
				return (ak_val){0};
			}
		}
		return (ak_val){.p = json_case_new(s, 'a', (ak_val){.p = a})};
	}
	case '{': {
		ps->s++;
		ak_map *m = ak_map_new(AK_K_REF, true, AK_K_REF, s);
		ws(ps);
		if (!eat(ps, '}')) {
			for (;;) {
				ws(ps);
				ak_str *k = str(ps);
				ws(ps);
				if (ps->failed || !eat(ps, ':')) {
					ak_release(k);
					fail(ps, "expected ':'%s", "");
					ak_release(m);
					return (ak_val){0};
				}
				ak_val v = value(ps, d);
				if (ps->failed) {
					ak_release(k);
					ak_release(m);
					return (ak_val){0};
				}
				// A member written twice: the last, as JavaScript's.
				ak_map_set(&m, (ak_val){.p = k}, v);
				ws(ps);
				if (eat(ps, ',')) continue;
				if (eat(ps, '}')) break;
				fail(ps, "expected ',' or '}'%s", "");
				ak_release(m);
				return (ak_val){0};
			}
		}
		return (ak_val){.p = json_case_new(s, 'o', (ak_val){.p = m})};
	}
	default: {
		// A number: an int when it's written as one and fits, else a
		// float (1.5, 1e3, 18446744073709551616).
		if (c != '-' && (c < '0' || c > '9')) break;
		const char *p = ps->s, *end = ps->end;
		bool neg = (*p == '-');
		if (neg) p++;
		if (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
			uint64_t u = (uint64_t)(uint8_t)(*p++ - '0');
			bool fits = true;
			while (p < end && (unsigned)(uint8_t)(*p - '0') <= 9) {
				uint64_t dg = (uint64_t)(uint8_t)(*p - '0');
				if (u > (UINT64_MAX - dg) / 10) {
					fits = false;
					break;
				}
				u = u * 10 + dg;
				p++;
			}
			if (fits && (p >= end || !is_num_tail(*p)) && u <= (uint64_t)INT64_MAX + (uint64_t)neg) {
				ps->s = p;
				return (ak_val){.p = json_case_new(s, 'i', (ak_val){.i = neg ? (int64_t)(0 - u) : (int64_t)u})};
			}
		}
		double f;
		if (!read_float(ps, &f)) return (ak_val){0};
		return (ak_val){.p = json_case_new(s, 'f', (ak_val){.f = f})};
	}
	}
	fail(ps, "expected a value%s", "");
	return (ak_val){0};
}

static ak_val value_of(parser *ps, const char *d);

// value reads a value of descriptor d's type; an array or an object is a
// level deeper (an option's value, read by its own call, is at its own).
static ak_val value(parser *ps, const char *d) {
	ws(ps);
	if (ps->s >= ps->end) {
		fail(ps, "expected a value%s", "");
		return (ak_val){0};
	}
	if (*d == '?' || (*ps->s != '[' && *ps->s != '{')) return value_of(ps, d);
	if (!enter(ps)) return (ak_val){0};
	ak_val v = value_of(ps, d);
	ps->depth--;
	return v;
}

static ak_val value_of(parser *ps, const char *d) {
	switch (*d) {
	case 'J':
		return json_any(ps, d);
	case '?':
		if (lit4(ps, "null")) return (ak_val){0};
		{
			ak_kind k = desc_kind(d + 1);
			ak_val v = value(ps, d + 1);
			if (ps->failed || k == AK_K_REF) return v;
			return (ak_val){.p = ak_box_new(k, v)};
		}
	case 'i': {
		int64_t iv = 0;
		if (!read_int(ps, &iv)) return (ak_val){0};
		return (ak_val){.i = iv};
	}
	case 'n':
		return sized(ps, d[1] - '0');
	case 'f': {
		double f = 0;
		if (!read_float(ps, &f)) return (ak_val){0};
		return (ak_val){.f = f};
	}
	case 'b':
		if (lit4(ps, "true")) return (ak_val){.i = 1};
		if (lit5(ps, "false")) return (ak_val){.i = 0};
		fail(ps, "expected true or false%s", "");
		return (ak_val){0};
	case 's':
		return (ak_val){.p = str(ps)};
	case 'r': {
		// A char: a string of one code point.
		ak_str *s = str(ps);
		if (!s) return (ak_val){0};
		size_t i = 0;
		uint32_t c = s->len ? ak_utf8_decode(s->data, s->len, &i) : 0;
		bool one = s->len && i == s->len;
		ak_release(s);
		if (!one) fail(ps, "expected a char: a string of one code point%s", "");
		return (ak_val){.i = one ? (int64_t)c : 0};
	}
	case 'y': {
		ak_str *s = str(ps);
		if (!s) return (ak_val){0};
		// base64
		static const char *tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		uint8_t *out = ak_alloc(s->len);
		size_t n = 0;
		uint32_t acc = 0;
		int bits = 0;
		for (uint32_t i = 0; i < s->len; i++) {
			char c = s->data[i];
			if (c == '=') break;
			const char *p = strchr(tab, c);
			if (!p || !c) {
				if (c == '-') p = tab + 62;
				else if (c == '_') p = tab + 63;
				else continue;
			}
			acc = acc << 6 | (uint32_t)(p - tab);
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				out[n++] = (uint8_t)(acc >> bits);
			}
		}
		ak_release(s);
		ak_bytes *b = ak_bytes_new(out, n);
		ak_free(out);
		return (ak_val){.p = b};
	}
	case '[': {
		const char *ed = d + 1;
		ak_kind ek = desc_kind(ed);
		// null is an empty array, as Go's encoding/json writes a nil slice.
		bool null = false;
		if (!eat(ps, '[')) {
			if (lit4(ps, "null")) null = true;
			else {
				fail(ps, "expected an array%s", "");
				return (ak_val){0};
			}
		}
		const ak_shape *es = NULL;
		if ((*ed == 'S' || *ed == 'E') && ps->t && ps->t->shape) es = ps->t->shape(ps->t->ctx, ed + 1, name_len(ed));
		ak_arr *a = ak_arr_new(ak_desc_arr_kind(ed, ek), es, 0);
		if (*ed == 's') a->h.flags = 1;
		if (null) return (ak_val){.p = a};
		ws(ps);
		if (eat(ps, ']')) return (ak_val){.p = a};
		for (;;) {
			ak_val v = value(ps, ed);
			if (AK_UNLIKELY(ps->failed)) {
				ak_release(a);
				return (ak_val){0};
			}
			ak_arr_push(&a, v);
			ws(ps);
			if (eat(ps, ',')) continue;
			if (AK_LIKELY(eat(ps, ']'))) break;
			fail(ps, "expected ',' or ']'%s", "");
			ak_release(a);
			return (ak_val){0};
		}
		return (ak_val){.p = a};
	}
	case '<': {
		// A set: an array of its elements (one written twice is one).
		const char *ed = d + 1;
		ak_kind ek = desc_kind(ed);
		bool null = lit(ps, "null");  // an empty set
		if (!null && !lit(ps, "[")) {
			fail(ps, "expected an array%s", "");
			return (ak_val){0};
		}
		ak_map *s = ak_set_new(ek, *ed == 's');
		if (null) return (ak_val){.p = s};
		ws(ps);
		if (lit(ps, "]")) return (ak_val){.p = s};
		for (;;) {
			ak_val v = value(ps, ed);
			if (ps->failed) {
				ak_release(s);
				return (ak_val){0};
			}
			ak_set_insert(&s, v);
			ws(ps);
			if (lit(ps, ",")) continue;
			if (lit(ps, "]")) break;
			fail(ps, "expected ',' or ']'%s", "");
			ak_release(s);
			return (ak_val){0};
		}
		return (ak_val){.p = s};
	}
	case '{': {
		const char *vd = d + 1;
		ak_kind vk = desc_kind(vd);
		bool null = lit(ps, "null");  // an empty map, as Go writes a nil one
		if (!null && !lit(ps, "{")) {
			fail(ps, "expected an object%s", "");
			return (ak_val){0};
		}
		ak_map *m = ak_map_new(AK_K_REF, true, vk, NULL);
		if (null) return (ak_val){.p = m};
		ws(ps);
		if (lit(ps, "}")) return (ak_val){.p = m};
		for (;;) {
			ws(ps);
			ak_str *k = str(ps);
			ws(ps);
			if (ps->failed || !lit(ps, ":")) {
				ak_release(k);
				fail(ps, "expected ':'%s", "");
				ak_release(m);
				return (ak_val){0};
			}
			ak_val v = value(ps, vd);
			if (ps->failed) {
				ak_release(k);
				ak_release(m);
				return (ak_val){0};
			}
			ak_map_set(&m, (ak_val){.p = k}, v);
			ws(ps);
			if (lit(ps, ",")) continue;
			if (lit(ps, "}")) break;
			fail(ps, "expected ',' or '}'%s", "");
			ak_release(m);
			return (ak_val){0};
		}
		return (ak_val){.p = m};
	}
	case 'S': {
		const ak_shape *s = ps->t && ps->t->shape ? ps->t->shape(ps->t->ctx, d + 1, name_len(d)) : NULL;
		if (!s) {
			fail(ps, "no type %s", d + 1);
			return (ak_val){0};
		}
		if (ak_shape_has(s, AK_HOOK_FROMJSON)) return own_json(ps, s);
		if (ak_link_bigint && ak_link_bigint->is(d + 1, name_len(d))) return json_bigint(ps, s);
		return object_struct(ps, s, d);
	}
	case 'e': {
		const char *const *cases;
		uint32_t n;
		if (!ps->t || !ps->t->cases || !ps->t->cases(ps->t->ctx, d + 1, name_len(d), &cases, &n)) {
			fail(ps, "no enum %s", d + 1);
			return (ak_val){0};
		}
		ak_str *s = str(ps);
		if (!s) return (ak_val){0};
		for (uint32_t i = 0; i < n; i++) {
			if (strcmp(cases[i], s->data) == 0) {
				ak_release(s);
				return (ak_val){.i = i};
			}
		}
		fail(ps, "not a case: %s", s->data);
		ak_release(s);
		return (ak_val){0};
	}
	case 'E': {
		const ak_shape *s = ps->t && ps->t->shape ? ps->t->shape(ps->t->ctx, d + 1, name_len(d)) : NULL;
		if (!s) {
			fail(ps, "no type %s", d + 1);
			return (ak_val){0};
		}
		if (ak_shape_has(s, AK_HOOK_FROMJSON)) return own_json(ps, s);
		if (ps->s < ps->end && *ps->s == '"') {
			ak_str *cn = str(ps);
			if (!cn) return (ak_val){0};
			for (uint16_t c = 0; c < s->ncases; c++) {
				if (strcmp(s->cases[c].name, cn->data) == 0 && s->cases[c].nfields == 0) {
					ak_release(cn);
					return (ak_val){.p = ak_enum_new(s, c)};
				}
			}
			fail(ps, "not a case without a payload: %s", cn->data);
			ak_release(cn);
			return (ak_val){0};
		}
		if (!lit(ps, "{")) {
			fail(ps, "expected a case of %s", s->name);
			return (ak_val){0};
		}
		ws(ps);
		ak_str *cn = str(ps);
		ws(ps);
		if (ps->failed || !lit(ps, ":")) {
			ak_release(cn);
			fail(ps, "expected ':'%s", "");
			return (ak_val){0};
		}
		int ci = -1;
		for (uint16_t c = 0; c < s->ncases; c++)
			if (strcmp(s->cases[c].name, cn->data) == 0) ci = c;
		if (ci < 0) {
			fail(ps, "not a case: %s", cn->data);
			ak_release(cn);
			return (ak_val){0};
		}
		ak_release(cn);
		const ak_case *cs = &s->cases[ci];
		ak_enum *e = ak_enum_new(s, (uint16_t)ci);
		extern const char *ak_json_case_desc(const ak_shape *s, int c, int i);
		ws(ps);
		// Its payload: an array of its fields, an object of them (as a
		// struct's), or its one field's value. The bracket is a level
		// deeper, as value's are.
		bool nested = ps->s < ps->end && (*ps->s == '[' || *ps->s == '{');
		if (nested && !enter(ps)) {
			if (cs->nfields) ak_release(e);
			return (ak_val){0};
		}
		if (lit(ps, "[")) {
			for (uint16_t i = 0; i < cs->nfields; i++) {
				if (i) {
					ws(ps);
					if (!lit(ps, ",")) {
						fail(ps, "expected ','%s", "");
						break;
					}
				}
				e->f[i] = value(ps, ak_json_case_desc(s, ci, i));
				if (ps->failed) break;
			}
			ws(ps);
			if (!ps->failed && !lit(ps, "]")) fail(ps, "expected ']'%s", "");
		} else if (lit(ps, "{")) {
			uint8_t *set = cs->nfields ? ak_alloc(cs->nfields) : NULL;
			ws(ps);
			if (!lit(ps, "}")) {
				for (;;) {
					ws(ps);
					ak_str *k = str(ps);
					if (!k) break;
					ws(ps);
					if (!lit(ps, ":")) {
						ak_release(k);
						fail(ps, "expected ':'%s", "");
						break;
					}
					int fi = -1;
					bool loose = false;
					for (uint16_t i = 0; i < cs->nfields; i++)
						if (cs->names && cs->names[i] && strcmp(cs->names[i], k->data) == 0) fi = i;
					for (uint16_t i = 0; fi < 0 && i < cs->nfields; i++)
						if (cs->names && cs->names[i] && snake_eq(cs->names[i], k->data, k->len)) fi = i, loose = true;
					ak_release(k);
					ws(ps);
					if (fi >= 0 && ak_json_case_desc(s, ci, fi)[0] != '?' && null_next(ps)) fi = -1;  // null: as if it weren't there
					if (fi < 0 || (loose && set[fi] == 2)) {
						if (!skip_value(ps)) break;  // a field it doesn't have
					} else {
						ak_val v = value(ps, ak_json_case_desc(s, ci, fi));
						if (ps->failed) break;
						ak_release_val(e->f[fi], (ak_kind)cs->kinds[fi]);  // written twice: the last
						e->f[fi] = v;
						set[fi] = loose ? 1 : 2;
					}
					ws(ps);
					if (lit(ps, ",")) continue;
					if (lit(ps, "}")) break;
					fail(ps, "expected ',' or '}'%s", "");
					break;
				}
			}
			for (uint16_t i = 0; i < cs->nfields && !ps->failed; i++)
				if (!set[i] && !zero_field(ps, ak_json_case_desc(s, ci, i), &e->f[i])) fail(ps, "a missing field %s", cs->names ? cs->names[i] : "");
			ak_free(set);
		} else if (cs->nfields == 1) {
			e->f[0] = value(ps, ak_json_case_desc(s, ci, 0));
		} else {
			fail(ps, "expected the case's payload%s", "");
		}
		if (nested) ps->depth--;
		ws(ps);
		if (!ps->failed && !lit(ps, "}")) fail(ps, "expected '}'%s", "");
		if (ps->failed) {
			if (cs->nfields) ak_release(e);
			return (ak_val){0};
		}
		return (ak_val){.p = e};
	}
	}
	fail(ps, "a bad type descriptor %s", d);
	return (ak_val){0};
}

ak_val ak_json_decode(const char *text, size_t len, const char *d, const ak_json_types *t) {
	jshape_entry shapes[JSHAPE_SLOTS];
	for (uint32_t i = 0; i < JSHAPE_SLOTS; i++) shapes[i].shape = NULL;
	parser ps = {.s = text, .end = text + len, .t = t, .shapes = shapes};
	ak_pieces_start_raw(&ps.pieces, text + len, 0, 0);
	ak_val v = value(&ps, d);
	ws(&ps);
	if (!ps.failed && ps.s != ps.end) fail(&ps, "more after the value%s", "");
	ak_pieces_end(&ps.pieces);
	if (ps.failed) {
		ak_release_val(v, desc_kind(d));
		if (ps.err) {
			ak_throw(ps.err);  // as the type's fromJSON threw it
			return (ak_val){0};
		}
		int line, col;
		pos_of(text, text + len, ps.s, &line, &col);
		ak_throw_msg("json: %d:%d: %s", line, col, ps.msg);
		return (ak_val){0};
	}
	return v;
}

// ---- Field descriptors ----
//
// A shape's field descriptors are what the compiler writes after each
// name, "name\0desc" (the name ends at its NUL, the descriptor follows),
// so the same names table carries both.

const char *ak_json_field_desc(const ak_shape *s, int i) {
	const char *n = s->names ? s->names[i] : NULL;
	if (!n) return "";
	const char *d = n + strlen(n) + 1;
	return *d ? d : (s->kinds[i] == AK_K_INT ? "i" : s->kinds[i] == AK_K_FLOAT ? "f" : s->kinds[i] == AK_K_BOOL ? "b" : "s");
}

const char *ak_json_case_desc(const ak_shape *s, int c, int i) {
	const ak_case *cs = &s->cases[c];
	const char *n = cs->names ? cs->names[i] : NULL;
	if (!n) return cs->kinds[i] == AK_K_INT ? "i" : cs->kinds[i] == AK_K_FLOAT ? "f" : cs->kinds[i] == AK_K_BOOL ? "b" : "s";
	const char *d = n + strlen(n) + 1;
	return *d ? d : "s";
}

// ---- Encoding ----

// Direct inline byte writer (spare-pointer style): writes into a 512-byte
// stack buffer first, then grows on the heap; avoids per-token calls into
// ak_strb_cstr.
typedef struct {
	char *buf, *p, *end;
	bool heap;
	char init[512];
} jout;

static inline void jout_init(jout *o) {
	o->buf = o->p = o->init;
	o->end = o->init + sizeof o->init;
	o->heap = false;
}

static AK_NOINLINE void jout_grow(jout *o, size_t need) {
	size_t len = (size_t)(o->p - o->buf);
	size_t cap = (size_t)(o->end - o->buf);
	size_t want = len + need;
	size_t ncap = cap ? cap * 2 : 1024;
	while (ncap < want) ncap *= 2;
	char *nb;
	if (o->heap) {
		nb = ak_realloc(o->buf, ncap);
	} else {
		nb = ak_alloc_raw(ncap);
		if (len) memcpy(nb, o->buf, len);
		o->heap = true;
	}
	o->buf = nb;
	o->p = nb + len;
	o->end = nb + ncap;
}

static inline void j_need(jout *o, size_t n) {
	if (AK_UNLIKELY((size_t)(o->end - o->p) < n)) jout_grow(o, n);
}

static inline void j_byte(jout *o, char c) {
	j_need(o, 1);
	*o->p++ = c;
}

static inline void j_bytes(jout *o, const char *s, size_t n) {
	if (!n) return;
	j_need(o, n);
	if (n <= 16) jcopy_small(o->p, s, n);
	else memcpy(o->p, s, n);
	o->p += n;
}

static inline void j_int(jout *o, int64_t v) {
	char tmp[24];
	char *p = ak_int_digits(v, tmp + sizeof tmp);
	j_bytes(o, p, (size_t)(tmp + sizeof tmp - p));
}

static inline void j_uint(jout *o, uint64_t v) {
	char tmp[24];
	char *p = ak_uint_digits(v, tmp + sizeof tmp);
	j_bytes(o, p, (size_t)(tmp + sizeof tmp - p));
}

static inline void j_bool(jout *o, bool v) {
	j_need(o, 5);
	if (v) {
		memcpy(o->p, "true", 4);
		o->p += 4;
	} else {
		memcpy(o->p, "false", 5);
		o->p += 5;
	}
}

static AK_NOINLINE void enc_str_escaped(jout *o, const char *s, size_t n, size_t esc) {
	j_need(o, esc + 2);
	*o->p++ = '"';
	if (esc) {
		if (esc <= 16) jcopy_small(o->p, s, esc);
		else memcpy(o->p, s, esc);
		o->p += esc;
	}
	size_t i = esc;
	while (i < n) {
		unsigned char c = (unsigned char)s[i++];
		switch (c) {
		case '"': j_bytes(o, "\\\"", 2); break;
		case '\\': j_bytes(o, "\\\\", 2); break;
		case '\n': j_bytes(o, "\\n", 2); break;
		case '\r': j_bytes(o, "\\r", 2); break;
		case '\t': j_bytes(o, "\\t", 2); break;
		default: {
			static const char hex[] = "0123456789abcdef";
			char u[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
			j_bytes(o, u, 6);
			break;
		}
		}
		if (i >= n) break;
		size_t next = find_escape(s, i, n);
		if (next > i) {
			j_bytes(o, s + i, next - i);
			i = next;
		}
	}
	j_byte(o, '"');
}

static inline void enc_str(jout *o, const char *s, size_t n) {
	size_t esc = find_escape(s, 0, n);
	if (AK_LIKELY(esc == n)) {
		j_need(o, n + 2);
		char *p = o->p;
		*p++ = '"';
		if (n <= 16) jcopy_small(p, s, n);
		else memcpy(p, s, n);
		p[n] = '"';
		o->p = p + n + 1;
		return;
	}
	enc_str_escaped(o, s, n, esc);
}

static inline void nl(jout *o, int indent, uint32_t depth) {
	if (AK_LIKELY(indent <= 0)) return;
	size_t sp = (size_t)indent * (size_t)depth;
	j_need(o, 1 + sp);
	*o->p++ = '\n';
	if (sp) memset(o->p, ' ', sp);
	o->p += sp;
}

// The encoder keeps the arrays and objects it's in on a stack of its own,
// not the C stack: a value nests as deep as the app made it (a long
// linked list of a recursive enum), and writing it takes no C stack per
// level.
typedef struct {
	const char *d;  // the container's descriptor: [T, <T, {T, S, E (a case with fields), (, mKV
	void *o;        // the container
	uint32_t i;     // its next item
	bool any;       // an item written
	bool val;       // mKV: item i's key is written, its value next
} enc_open;

typedef struct {
	jout o;
	const ak_json_types *t;
	int indent;
	AK_VEC(enc_open) open;
	AK_VEC(void *) held;  // what types' own toJSON gave, written as their frames go, let go of at the end
	jshape_entry *shapes;
} encoder;

static inline void open_(encoder *e, const char *d, void *o, const char *text, size_t n) {
	j_bytes(&e->o, text, n);
	ak_vec_push(&e->open, ((enc_open){d, o, 0, false, false}));
}

// enc_value writes v whole if it's a scalar, else opens it: its items are
// written as enc_step reaches them.
static void enc_value(encoder *e, ak_val v, const char *d) {
	jout *o = &e->o;
	while (*d == '?') {
		if (!v.p) {
			j_bytes(o, "null", 4);
			return;
		}
		if (desc_kind(d + 1) != AK_K_REF) v = ((ak_box *)v.p)->v;
		d++;
	}
	if ((*d == 'S' || *d == 'E') && v.p) {
		// A type with its own JSON: what its toJSON gives, written as that
		// is (kept until it's written).
		const ak_obj *ob = v.p;
		const ak_shape *s = ob->tag == AK_TAG_STRUCT ? ((const ak_struct *)ob)->shape : ob->tag == AK_TAG_ENUM ? ((const ak_enum *)ob)->shape : NULL;
		if (AK_UNLIKELY(s && ak_shape_has(s, AK_HOOK_TOJSON))) {
			ak_val j = ak_shape_call(s, AK_HOOK_TOJSON, &v, 1);
			if (desc_kind(s->jdesc) == AK_K_REF && j.p) ak_vec_push(&e->held, j.p);
			enc_value(e, j, s->jdesc);
			return;
		}
	}
	switch (*d) {
	case 'i':
		j_int(o, v.i);
		return;
	case 'n':
		if (d[1] - '0' == AK_U64) j_uint(o, (uint64_t)v.i);
		else j_int(o, v.i);
		return;
	case 'f':
		if (AK_UNLIKELY(v.f != v.f || v.f == INFINITY || v.f == -INFINITY)) {
			if (e->t && e->t->nonfinite) {
				const char *w = v.f != v.f ? "NaN" : v.f > 0 ? "Infinity" : "-Infinity";
				j_bytes(o, w, strlen(w));
			} else {
				j_bytes(o, "null", 4);
			}
		} else {
			j_need(o, 36);
			int n = ak_float_text(o->p, v.f);
			if (AK_UNLIKELY(e->t && e->t->points)) {
				bool whole = true;
				for (int i = 0; i < n; i++) {
					char c = o->p[i];
					if (c == '.' || c == 'e' || c == 'E' || c == 'n' || c == 'N' || c == 'I') {
						whole = false;
						break;
					}
				}
				o->p += n;
				if (whole) {
					o->p[0] = '.';
					o->p[1] = '0';
					o->p += 2;
				}
			} else {
				o->p += n;
			}
		}
		return;
	case 'b':
		j_bool(o, v.i != 0);
		return;
	case 's': {
		ak_str *s = v.p;
		if (AK_LIKELY(s != NULL)) enc_str(o, s->data, s->len);
		else j_bytes(o, "\"\"", 2);
		return;
	}
	case 'r': {
		char u[4];
		enc_str(o, u, ak_utf8_encode((uint32_t)v.i, u));
		return;
	}
	case 'y': {
		static const char *tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		ak_bytes *by = v.p;
		uint32_t n = by ? by->len : 0;
		size_t encn = (size_t)((n + 2) / 3) * 4;
		j_need(o, encn + 2);
		char *w = o->p;
		*w++ = '"';
		for (uint32_t i = 0; i < n; i += 3) {
			uint32_t x = (uint32_t)by->data[i] << 16 | (i + 1 < n ? (uint32_t)by->data[i + 1] << 8 : 0) | (i + 2 < n ? by->data[i + 2] : 0);
			*w++ = tab[x >> 18 & 63];
			*w++ = tab[x >> 12 & 63];
			*w++ = i + 1 < n ? tab[x >> 6 & 63] : '=';
			*w++ = i + 2 < n ? tab[x & 63] : '=';
		}
		*w++ = '"';
		o->p = w;
		return;
	}
	case '[':
	case '<':
		open_(e, d, v.p, "[", 1);
		return;
	case '{':
	case 'S':
	case 'm':
		if (*d == 'S' && AK_UNLIKELY(ak_link_bigint && ak_link_bigint->is(d + 1, name_len(d)))) {
			ak_strb b = {0};
			ak_link_bigint->write(&b, ((ak_struct *)v.p)->f[0].p);
			j_bytes(o, b.b.data ? (const char *)b.b.data : b.small, ak_strb_len(&b));
			ak_strb_free(&b);
			return;
		}
		open_(e, d, v.p, "{", 1);
		return;
	case '(':
		open_(e, d, v.p, "(", 1);
		return;
	case 'e': {
		const ak_json_types *t = e->t;
		const char *const *cases;
		uint32_t n;
		if (t && t->cases && t->cases(t->ctx, d + 1, name_len(d), &cases, &n) && v.i >= 0 && (uint64_t)v.i < n) enc_str(o, cases[v.i], strlen(cases[v.i]));
		else j_int(o, v.i);
		return;
	}
	case 'J': {
		ak_enum *en = v.p;
		const ak_case *c = en ? &en->shape->cases[ak_enum_case(en)] : NULL;
		switch (c ? c->name[0] : 'n') {
		case 'b': j_bool(o, en->f[0].i != 0); return;
		case 'i': j_int(o, en->f[0].i); return;
		case 'f': enc_value(e, en->f[0], "f"); return;
		case 's': enc_value(e, en->f[0], "s"); return;
		case 'a': open_(e, d, en->f[0].p, "[", 1); return;
		case 'o': open_(e, d, en->f[0].p, "{", 1); return;
		}
		j_bytes(o, "null", 4);
		return;
	}
	case 'E': {
		ak_enum *en = v.p;
		const ak_case *c = &en->shape->cases[ak_enum_case(en)];
		if (c->nfields == 0) {
			enc_str(o, c->name, strlen(c->name));
			return;
		}
		j_byte(o, '{');
		enc_str(o, c->name, strlen(c->name));
		open_(e, d, en, e->indent > 0 ? ": [" : ":[", e->indent > 0 ? 3 : 2);
		return;
	}
	}
	j_bytes(o, "null", 4);
}

// enc_step writes the innermost open container's next item, or closes it.
static void enc_step(encoder *e) {
	jout *out = &e->o;
	uint32_t depth = e->open.len - 1;
	enc_open *o = &e->open.data[depth];
	ak_val item = {0};
	const char *id = NULL;
	const char *key = NULL;
	size_t keylen = 0;
	bool key_plain = false;
	bool done = false;
	char kind = *o->d;
	if (kind == 'J') kind = o->o && ((ak_obj *)o->o)->tag == AK_TAG_ARR ? 'a' : 'o';
	switch (kind) {
	case 'a':
	case 'o':
		if (kind == 'a') {
			ak_arr *a = o->o;
			if (!a || o->i >= a->len) done = true;
			else item = ak_arr_get(a, o->i++), id = o->d;
		} else {
			ak_map *m = o->o;
			while (m && o->i < m->len && m->dead[o->i]) o->i++;
			if (!m || o->i >= m->len) {
				done = true;
			} else {
				ak_str *k = m->keys[o->i].p;
				key = k->data, keylen = k->len;
				item = m->vals[o->i++], id = o->d;
			}
		}
		break;
	case '[': {
		ak_arr *a = o->o;
		if (!a || o->i >= a->len) done = true;
		else item = ak_arr_get(a, o->i++), id = o->d + 1;
		break;
	}
	case '<':
	case '{': {
		ak_map *m = o->o;
		while (m && o->i < m->len && m->dead[o->i]) o->i++;
		if (!m || o->i >= m->len) {
			done = true;
		} else if (*o->d == '<') {
			item = m->keys[o->i++], id = o->d + 1;
		} else {
			ak_str *k = m->keys[o->i].p;
			key = k->data, keylen = k->len;
			item = m->vals[o->i++], id = o->d + 1;
		}
		break;
	}
	case 'S':
	case '(': {
		ak_struct *s = o->o;
		if (!s || o->i >= s->shape->nfields) {
			done = true;
		} else {
			// Look up on each field: encoding a nested struct may evict s's slot.
			const jshape_entry *se = jshape_get(e->shapes, s->shape);
			if (AK_LIKELY(se != NULL)) {
				const jfield_info *fi = &se->f[o->i];
				if (*o->d == 'S') {
					key = fi->name;
					keylen = fi->nlen;
					key_plain = fi->plain;
				}
				id = fi->fd;
			} else {
				if (*o->d == 'S') {
					key = s->shape->names ? s->shape->names[o->i] : "";
					keylen = strlen(key);
				}
				id = ak_json_field_desc(s->shape, (int)o->i);
			}
			item = s->f[o->i++];
		}
		break;
	}
	case 'm': {
		ak_map *m = o->o;
		const char *kd = o->d + 1;
		if (o->val) {
			o->val = false;
			if (e->indent > 0) j_bytes(out, ": ", 2);
			else j_byte(out, ':');
			item = m->vals[o->i++];
			enc_value(e, item, desc_end(kd));
			return;
		}
		while (m && o->i < m->len && m->dead[o->i]) o->i++;
		if (!m || o->i >= m->len) {
			done = true;
			break;
		}
		if (o->any) j_byte(out, ',');
		o->any = true;
		o->val = true;
		nl(out, e->indent, depth + 1);
		enc_value(e, m->keys[o->i], kd);  // last: it may open the key
		return;
	}
	case 'E': {
		ak_enum *en = o->o;
		const ak_case *c = &en->shape->cases[ak_enum_case(en)];
		if (o->i >= c->nfields) {
			j_bytes(out, "]}", 2);
			e->open.len--;
			return;
		}
		if (o->any) j_byte(out, ',');
		o->any = true;
		id = ak_json_case_desc(en->shape, ak_enum_case(en), (int)o->i);
		item = en->f[o->i++];
		enc_value(e, item, id);
		return;
	}
	}
	if (done) {
		if (o->any) nl(out, e->indent, depth);
		j_byte(out, kind == '[' || kind == '<' || kind == 'a' ? ']' : kind == '(' ? ')' : '}');
		e->open.len--;
		return;
	}
	if (o->any) j_byte(out, ',');
	o->any = true;
	nl(out, e->indent, depth + 1);
	if (key) {
		if (AK_LIKELY(key_plain)) {
			j_need(out, keylen + 4);
			char *p = out->p;
			*p++ = '"';
			if (keylen <= 16) jcopy_small(p, key, keylen);
			else memcpy(p, key, keylen);
			p += keylen;
			*p++ = '"';
			*p++ = ':';
			if (e->indent > 0) *p++ = ' ';
			out->p = p;
		} else {
			enc_str(out, key, keylen);
			if (e->indent > 0) j_bytes(out, ": ", 2);
			else j_byte(out, ':');
		}
	}
	enc_value(e, item, id);  // last: opening item grows the stack under o
}

ak_str *ak_json_encode(ak_val v, const char *d, const ak_json_types *t, int indent) {
	jshape_entry shapes[JSHAPE_SLOTS];
	for (uint32_t i = 0; i < JSHAPE_SLOTS; i++) shapes[i].shape = NULL;
	encoder e = {0};
	jout_init(&e.o);
	e.t = t;
	e.indent = indent;
	e.shapes = shapes;
	enc_value(&e, v, d);
	while (e.open.len) enc_step(&e);
	ak_vec_free(&e.open);
	for (uint32_t i = 0; i < e.held.len; i++) ak_release(e.held.data[i]);
	ak_vec_free(&e.held);
	size_t len = (size_t)(e.o.p - e.o.buf);
	if (e.o.heap) {
		ak_buf b = {.data = (uint8_t *)e.o.buf, .len = len, .cap = (size_t)(e.o.end - e.o.buf)};
		return ak_str_of_buf(&b);
	}
	return len ? ak_str_new(e.o.buf, len) : ak_str_empty();
}

// ---- A value as a json.Value, directly ----
//
// ak_json_value builds what ak_json_encode would write of v, read back
// as a json.Value (ak_json_decode by J<name>;, with points: a float
// stays one), without the text: each case as that round trip makes it.
// It walks v by its descriptor as the encoder does, its open containers
// on a stack of its own (a value however deep takes no C stack per
// level), and builds the Value's arrays and objects bottom up. What it
// can share it does: a string is the same string, a json.Value inside
// v the same Value (unless it holds a float the round trip changes:
// NaN and the infinities, which it makes null, or -0, 0). A struct's
// field names are made once a conversion, each name's string shared by
// every object of that struct's.

typedef struct {
	const char *d;   // the source container's descriptor ([T, <T, {T, S, E, J)
	void *o;         // the source container (a J's: its array or map)
	uint32_t i;      // its next item
	bool obj;        // what's built: an object (map), else an array
	ak_arr *arr;     // the array being built
	ak_map *map;     // the object being built
	ak_str *wrap;    // E: the case's name (the array built goes in {name: [...]})
	ak_str *key;     // the key it goes in, in the object open below it
} vframe;

// A struct's field names as strings, made once a shape a conversion.
typedef struct {
	const ak_shape *s;
	ak_str **names;
} vnames;

#define VNAMES 16

typedef struct {
	const ak_json_types *t;
	const ak_shape *js;  // json.Value's shape
	uint16_t cn, cb, ci, cf, cs, ca, co;  // its cases
	AK_VEC(vframe) open;
	AK_VEC(void *) held;  // what types' own toJSON gave, let go of at the end
	vnames names[VNAMES];
	ak_val result;
	bool failed;
} vconv;

static ak_val vcase(vconv *c, uint16_t k, ak_val v) {
	ak_enum *e = ak_enum_new(c->js, k);
	e->f[0] = v;
	return (ak_val){.p = e};
}

static ak_val vnull(vconv *c) { return (ak_val){.p = ak_enum_new(c->js, c->cn)}; }
static ak_val vstr(vconv *c, ak_str *s) { return vcase(c, c->cs, (ak_val){.p = s}); }

static ak_str *field_name(vconv *c, const ak_shape *s, uint32_t i) {
	vnames *n = &c->names[((uintptr_t)s >> 4) % VNAMES];
	if (n->s != s) {
		if (n->names) {
			for (uint32_t k = 0; k < n->s->nfields; k++) ak_release(n->names[k]);
			ak_free(n->names);
		}
		n->s = s;
		n->names = ak_alloc(sizeof(ak_str *) * (s->nfields ? s->nfields : 1));
		for (uint32_t k = 0; k < s->nfields; k++) {
			const char *name = s->names ? s->names[k] : "";
			n->names[k] = ak_str_new(name, strlen(name));
		}
	}
	return ak_retain(n->names[i]);
}

// jclean: whether the json.Value v holds no float the round trip
// changes (NaN and the infinities, written null; -0, written 0): then
// it's itself.
static bool jclean(vconv *c, ak_enum *v) {
	AK_VEC(ak_enum *) todo = {0};
	ak_vec_push(&todo, v);
	bool clean = true;
	while (clean && todo.len) {
		ak_enum *e = todo.data[--todo.len];
		uint16_t k = ak_enum_case(e);
		if (k == c->cf) {
			double f = e->f[0].f;
			clean = f == f && f != INFINITY && f != -INFINITY && !(f == 0 && signbit(f));
		} else if (k == c->ca) {
			ak_arr *a = e->f[0].p;
			for (uint32_t i = 0; a && i < a->len; i++) ak_vec_push(&todo, (ak_enum *)ak_arr_get(a, i).p);
		} else if (k == c->co) {
			ak_map *m = e->f[0].p;
			for (uint32_t i = 0; m && i < m->len; i++)
				if (!m->dead[i]) ak_vec_push(&todo, (ak_enum *)m->vals[i].p);
		}
	}
	ak_vec_free(&todo);
	return clean;
}

static void vopen(vconv *c, const char *d, void *o, bool obj, ak_str *wrap) {
	vframe f = {d, o, 0, obj, NULL, NULL, wrap, NULL};
	if (obj) f.map = ak_map_new(AK_K_REF, true, AK_K_REF, c->js);
	else f.arr = ak_arr_new(AK_K_REF, c->js, 0);
	ak_vec_push(&c->open, f);
}

// vvalue converts v (of descriptor d, borrowed): true with *out (owned)
// when it's done, false when it opened a container whose items come
// next.
static bool vvalue(vconv *c, ak_val v, const char *d, ak_val *out) {
	while (*d == '?') {
		if (!v.p) {
			*out = vnull(c);
			return true;
		}
		if (desc_kind(d + 1) != AK_K_REF) v = ((ak_box *)v.p)->v;
		d++;
	}
	if ((*d == 'S' || *d == 'E') && v.p) {
		// A type with its own JSON: what its toJSON gives, as that is.
		const ak_obj *o = v.p;
		const ak_shape *s = o->tag == AK_TAG_STRUCT ? ((const ak_struct *)o)->shape : o->tag == AK_TAG_ENUM ? ((const ak_enum *)o)->shape : NULL;
		if (s && ak_shape_has(s, AK_HOOK_TOJSON)) {
			ak_val j = ak_shape_call(s, AK_HOOK_TOJSON, &v, 1);
			if (desc_kind(s->jdesc) == AK_K_REF && j.p) ak_vec_push(&c->held, j.p);
			return vvalue(c, j, s->jdesc, out);
		}
	}
	switch (*d) {
	case 'i':
		*out = vcase(c, c->ci, v);
		return true;
	case 'n':
		// A u64 past int's range is written as its digits, which read
		// back as a float.
		if (d[1] - '0' == AK_U64 && v.i < 0) *out = vcase(c, c->cf, (ak_val){.f = (double)(uint64_t)v.i});
		else *out = vcase(c, c->ci, v);
		return true;
	case 'f':
		// NaN and the infinities are written null, -0 as 0; any other
		// float as the shortest digits that read back as it.
		if (v.f != v.f || v.f == INFINITY || v.f == -INFINITY) *out = vnull(c);
		else *out = vcase(c, c->cf, (ak_val){.f = v.f == 0 ? 0.0 : v.f});
		return true;
	case 'b':
		*out = vcase(c, c->cb, (ak_val){.i = v.i != 0});
		return true;
	case 's':
		*out = vstr(c, v.p ? ak_retain(v.p) : ak_str_empty());
		return true;
	case 'r': {
		char u[4];
		*out = vstr(c, ak_str_new(u, ak_utf8_encode((uint32_t)v.i, u)));
		return true;
	}
	case 'y': {
		static const char *tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		ak_bytes *by = v.p;
		uint32_t n = by ? by->len : 0;
		ak_str *s = ak_str_raw((size_t)(n + 2) / 3 * 4);
		char *w = s->data;
		for (uint32_t i = 0; i < n; i += 3) {
			uint32_t x = (uint32_t)by->data[i] << 16 | (i + 1 < n ? (uint32_t)by->data[i + 1] << 8 : 0) | (i + 2 < n ? by->data[i + 2] : 0);
			*w++ = tab[x >> 18 & 63];
			*w++ = tab[x >> 12 & 63];
			*w++ = i + 1 < n ? tab[x >> 6 & 63] : '=';
			*w++ = i + 2 < n ? tab[x & 63] : '=';
		}
		*out = vstr(c, s);
		return true;
	}
	case '[':
	case '<':
		vopen(c, d, v.p, false, NULL);
		return false;
	case '{':
		vopen(c, d, v.p, true, NULL);
		return false;
	case 'S':
		if (ak_link_bigint && ak_link_bigint->is(d + 1, name_len(d))) {
			// std/bigint's BigInt is written as all its digits: an int
			// when they fit, else the nearest float.
			ak_strb b = {0};
			ak_link_bigint->write(&b, ((ak_struct *)v.p)->f[0].p);
			ak_str *digits = ak_strb_finish(&b);
			int64_t iv;
			if (json_int(digits->data, digits->data + digits->len, &iv)) {
				*out = vcase(c, c->ci, (ak_val){.i = iv});
			} else {
				double f = strtod(digits->data, NULL);
				if (isinf(f)) {
					ak_throw_msg("json: a number out of range");
					c->failed = true;
					*out = vnull(c);
				} else {
					*out = vcase(c, c->cf, (ak_val){.f = f});
				}
			}
			ak_release(digits);
			return true;
		}
		vopen(c, d, v.p, true, NULL);
		return false;
	case 'e': {
		const ak_json_types *t = c->t;
		const char *const *cases;
		uint32_t n;
		if (t && t->cases && t->cases(t->ctx, d + 1, name_len(d), &cases, &n) && v.i >= 0 && (uint64_t)v.i < n) *out = vstr(c, ak_str_new(cases[v.i], strlen(cases[v.i])));
		else *out = vcase(c, c->ci, v);
		return true;
	}
	case 'J': {
		ak_enum *en = v.p;
		if (!en) {
			*out = vnull(c);
			return true;
		}
		if (jclean(c, en)) {
			*out = (ak_val){.p = ak_retain(en)};
			return true;
		}
		uint16_t k = ak_enum_case(en);
		if (k == c->ca || k == c->co) {
			vopen(c, d, en->f[0].p, k == c->co, NULL);
			return false;
		}
		return vvalue(c, en->f[0], "f", out);  // a float the round trip changes
	}
	case 'E': {
		ak_enum *en = v.p;
		const ak_case *cs = &en->shape->cases[ak_enum_case(en)];
		ak_str *name = ak_str_new(cs->name, strlen(cs->name));
		if (cs->nfields == 0) {
			*out = vstr(c, name);
			return true;
		}
		// {"case": [its fields]}
		vopen(c, d, en, false, name);
		return false;
	}
	}
	// What JSON writes as null (and what only print writes: a tuple, a
	// map from other than strings, which JSON can't read back).
	*out = vnull(c);
	return true;
}

// vput puts a finished value (owned) in the innermost open container,
// under key (owned) in an object; with none open, it's the result.
static void vput(vconv *c, ak_str *key, ak_val v) {
	if (!c->open.len) {
		c->result = v;
		return;
	}
	vframe *f = &c->open.data[c->open.len - 1];
	if (f->obj) ak_map_set(&f->map, (ak_val){.p = key}, v);
	else ak_arr_push(&f->arr, v);
}

// vstep converts the innermost open container's next item, or closes it.
static void vstep(vconv *c) {
	vframe *f = &c->open.data[c->open.len - 1];
	ak_val item = {0};
	const char *id = NULL;
	ak_str *key = NULL;
	bool done = false;
	char kind = *f->d;
	if (kind == 'J') kind = f->obj ? 'o' : 'a';
	switch (kind) {
	case 'a': {
		ak_arr *a = f->o;
		if (!a || f->i >= a->len) done = true;
		else item = ak_arr_get(a, f->i++), id = f->d;
		break;
	}
	case 'o': {
		ak_map *m = f->o;
		while (m && f->i < m->len && m->dead[f->i]) f->i++;
		if (!m || f->i >= m->len) done = true;
		else key = ak_retain(m->keys[f->i].p), item = m->vals[f->i++], id = f->d;
		break;
	}
	case '[': {
		ak_arr *a = f->o;
		if (!a || f->i >= a->len) done = true;
		else item = ak_arr_get(a, f->i++), id = f->d + 1;
		break;
	}
	case '<':
	case '{': {
		ak_map *m = f->o;
		while (m && f->i < m->len && m->dead[f->i]) f->i++;
		if (!m || f->i >= m->len) done = true;
		else if (kind == '<') item = m->keys[f->i++], id = f->d + 1;
		else key = ak_retain(m->keys[f->i].p), item = m->vals[f->i++], id = f->d + 1;
		break;
	}
	case 'S': {
		ak_struct *s = f->o;
		if (!s || f->i >= s->shape->nfields) {
			done = true;
		} else {
			key = field_name(c, s->shape, f->i);
			id = ak_json_field_desc(s->shape, (int)f->i);
			item = s->f[f->i++];
		}
		break;
	}
	case 'E': {
		ak_enum *en = f->o;
		const ak_case *cs = &en->shape->cases[ak_enum_case(en)];
		if (f->i >= cs->nfields) done = true;
		else id = ak_json_case_desc(en->shape, ak_enum_case(en), (int)f->i), item = en->f[f->i++];
		break;
	}
	default:
		done = true;
	}
	if (done) {
		vframe g = c->open.data[--c->open.len];
		ak_val v = g.obj ? vcase(c, c->co, (ak_val){.p = g.map}) : vcase(c, c->ca, (ak_val){.p = g.arr});
		if (g.wrap) {
			ak_map *m = ak_map_new(AK_K_REF, true, AK_K_REF, c->js);
			ak_map_set(&m, (ak_val){.p = g.wrap}, v);
			v = vcase(c, c->co, (ak_val){.p = m});
		}
		vput(c, g.key, v);
		return;
	}
	ak_val v;
	if (vvalue(c, item, id, &v)) vput(c, key, v);
	else c->open.data[c->open.len - 1].key = key;  // it opened: its key waits on it
}

ak_val ak_json_value(ak_val v, const char *d, const char *jd, const ak_json_types *t) {
	const ak_shape *js = t && t->shape ? t->shape(t->ctx, jd + 1, name_len(jd)) : NULL;
	if (!js || json_case(js, 'n') < 0) {
		ak_throw_msg("json: no type %s", jd + 1);
		return (ak_val){0};
	}
	vconv c = {.t = t, .js = js};
	c.cn = (uint16_t)json_case(js, 'n'), c.cb = (uint16_t)json_case(js, 'b'), c.ci = (uint16_t)json_case(js, 'i');
	c.cf = (uint16_t)json_case(js, 'f'), c.cs = (uint16_t)json_case(js, 's'), c.ca = (uint16_t)json_case(js, 'a');
	c.co = (uint16_t)json_case(js, 'o');
	ak_val out;
	if (vvalue(&c, v, d, &out)) c.result = out;
	while (c.open.len) vstep(&c);
	ak_vec_free(&c.open);
	for (uint32_t i = 0; i < c.held.len; i++) ak_release(c.held.data[i]);
	ak_vec_free(&c.held);
	for (int i = 0; i < VNAMES; i++) {
		vnames *n = &c.names[i];
		if (!n->names) continue;
		for (uint32_t k = 0; k < n->s->nfields; k++) ak_release(n->names[k]);
		ak_free(n->names);
	}
	if (c.failed) {
		ak_release(c.result.p);
		return (ak_val){0};
	}
	return c.result;
}

#include "rt/rt.h"

// An insertion-ordered hash map (and set, when val_kind is AK_K_VOID):
// entries live in dense arrays (keys, vals, dead) in insertion order,
// indexed by a 16-way SIMD/SWAR SwissTable (single allocation:
// ctrl[nslots + 16] with 16-byte mirrored tail + uint32_t idx[nslots]).
// Control bytes: 0x00..0x7F occupied (7-bit h2 fingerprint), 0x80 empty,
// 0xFE deleted (tombstone). Triangular group probing covers all power-of-2
// table sizes >= 16 with adaptive load factor (75% up to 128K slots,
// 87.5% at 256K+ slots) and tombstone-free erase when adjacent empty
// slots prevent any 16-slot probe window from crossing the erased slot.

#if defined(__ARM_NEON) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && !defined(__FILC__)
#include <arm_neon.h>
#define AK_SWISS_NEON 1
#elif defined(__SSE2__) && !defined(__FILC__)
#include <emmintrin.h>
#define AK_SWISS_SSE2 1
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#define AK_SWISS_WASM 1
#endif

#define CTRL_EMPTY   0x80u
#define CTRL_DELETED 0xFEu
#define GROUP_W      16u

static inline uint8_t *map_ctrl(const ak_map *m) { return (uint8_t *)m->slots; }
static inline uint32_t *map_idx(const ak_map *m) { return (uint32_t *)((uint8_t *)m->slots + m->nslots + GROUP_W); }
static inline size_t swiss_bytes(uint32_t nslots) { return (size_t)nslots + GROUP_W + sizeof(uint32_t) * (size_t)nslots; }

static inline uint32_t max_load(uint32_t nslots) {
	return nslots >= 262144u ? nslots - (nslots >> 3) : nslots - (nslots >> 2);
}

static inline void set_ctrl(uint8_t *ctrl, uint32_t mask, uint32_t pos, uint8_t tag) {
	ctrl[pos] = tag;
	ctrl[((pos - GROUP_W) & mask) + GROUP_W] = tag;
}

static inline void *alloc_swiss(uint32_t nslots) {
	void *p = ak_alloc_raw(swiss_bytes(nslots));
	memset(p, (int)CTRL_EMPTY, (size_t)nslots + GROUP_W);
	return p;
}

// ---- 16-way SIMD / SWAR control-group matching ----

#if defined(AK_SWISS_NEON)

typedef uint64_t gmask_t;

static inline gmask_t neon_nibbles(uint8x16_t eq) {
	uint8x8_t n = vshrn_n_u16(vreinterpretq_u16_u8(eq), 4);
	return vget_lane_u64(vreinterpret_u64_u8(n), 0) & 0x1111111111111111ull;
}

static inline gmask_t group_match(const uint8_t *g, uint8_t tag) {
	return neon_nibbles(vceqq_u8(vld1q_u8(g), vdupq_n_u8(tag)));
}

static inline gmask_t group_match_empty(const uint8_t *g) {
	return neon_nibbles(vceqq_u8(vld1q_u8(g), vdupq_n_u8(CTRL_EMPTY)));
}

static inline gmask_t group_match_empty_or_deleted(const uint8_t *g) {
	return neon_nibbles(vreinterpretq_u8_s8(vcltq_s8(vreinterpretq_s8_u8(vld1q_u8(g)), vdupq_n_s8(0))));
}

static inline uint32_t gmask_first(gmask_t m) { return (uint32_t)(__builtin_ctzll(m) >> 2); }
static inline gmask_t gmask_next(gmask_t m) { return m & (m - 1); }
static inline uint32_t gmask_last_dist(gmask_t m) { return 1u + (uint32_t)(__builtin_clzll(m) >> 2); }

#elif defined(AK_SWISS_SSE2)

typedef uint32_t gmask_t;

static inline gmask_t group_match(const uint8_t *g, uint8_t tag) {
	__m128i v = _mm_loadu_si128((const __m128i *)g);
	return (uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8((char)tag)));
}

static inline gmask_t group_match_empty(const uint8_t *g) {
	return group_match(g, CTRL_EMPTY);
}

static inline gmask_t group_match_empty_or_deleted(const uint8_t *g) {
	return (uint32_t)_mm_movemask_epi8(_mm_loadu_si128((const __m128i *)g));
}

static inline uint32_t gmask_first(gmask_t m) { return (uint32_t)__builtin_ctz(m); }
static inline gmask_t gmask_next(gmask_t m) { return m & (m - 1); }
static inline uint32_t gmask_last_dist(gmask_t m) { return (uint32_t)__builtin_clz(m) - 15u; }

#elif defined(AK_SWISS_WASM)

typedef uint32_t gmask_t;

static inline gmask_t group_match(const uint8_t *g, uint8_t tag) {
	v128_t v = wasm_v128_load(g);
	return (uint32_t)wasm_i8x16_bitmask(wasm_i8x16_eq(v, wasm_i8x16_splat((int8_t)tag)));
}

static inline gmask_t group_match_empty(const uint8_t *g) {
	return group_match(g, CTRL_EMPTY);
}

static inline gmask_t group_match_empty_or_deleted(const uint8_t *g) {
	return (uint32_t)wasm_i8x16_bitmask(wasm_v128_load(g));
}

static inline uint32_t gmask_first(gmask_t m) { return (uint32_t)__builtin_ctz(m); }
static inline gmask_t gmask_next(gmask_t m) { return m & (m - 1); }
static inline uint32_t gmask_last_dist(gmask_t m) { return (uint32_t)__builtin_clz(m) - 15u; }

#else

typedef uint32_t gmask_t;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline uint32_t swar_pack8(uint64_t hi_bits) {
	return (uint32_t)(((hi_bits >> 7) * 0x0102040810204080ull) >> 56);
}

static inline gmask_t group_match(const uint8_t *g, uint8_t tag) {
	const uint64_t ones = 0x0101010101010101ull;
	const uint64_t highs = 0x8080808080808080ull;
	uint64_t pat = ones * tag, w0, w1;
	memcpy(&w0, g, 8);
	memcpy(&w1, g + 8, 8);
	uint64_t x0 = w0 ^ pat, x1 = w1 ^ pat;
	uint64_t m0 = (x0 - ones) & ~x0 & highs;
	uint64_t m1 = (x1 - ones) & ~x1 & highs;
	return swar_pack8(m0) | (swar_pack8(m1) << 8);
}

static inline gmask_t group_match_empty(const uint8_t *g) {
	return group_match(g, CTRL_EMPTY);
}

static inline gmask_t group_match_empty_or_deleted(const uint8_t *g) {
	const uint64_t highs = 0x8080808080808080ull;
	uint64_t w0, w1;
	memcpy(&w0, g, 8);
	memcpy(&w1, g + 8, 8);
	return swar_pack8(w0 & highs) | (swar_pack8(w1 & highs) << 8);
}
#else
static inline gmask_t group_match(const uint8_t *g, uint8_t tag) {
	uint32_t m = 0;
	for (uint32_t i = 0; i < 16; i++)
		if (g[i] == tag) m |= 1u << i;
	return m;
}
static inline gmask_t group_match_empty(const uint8_t *g) { return group_match(g, CTRL_EMPTY); }
static inline gmask_t group_match_empty_or_deleted(const uint8_t *g) {
	uint32_t m = 0;
	for (uint32_t i = 0; i < 16; i++)
		if (g[i] & 0x80u) m |= 1u << i;
	return m;
}
#endif

static inline uint32_t gmask_first(gmask_t m) { return (uint32_t)__builtin_ctz(m); }
static inline gmask_t gmask_next(gmask_t m) { return m & (m - 1); }
static inline uint32_t gmask_last_dist(gmask_t m) { return (uint32_t)__builtin_clz(m) - 15u; }

#endif

// ---- Key kinds & Steele-Vigna hashing ----

static inline ak_kind key_kind(const ak_map *m) { return (ak_kind)(m->h.aux & 0xf); }
static inline ak_kind val_kind(const ak_map *m) { return (ak_kind)(m->h.aux >> 4); }
static inline bool is_str(ak_val v) { return v.p && ((const ak_obj *)v.p)->tag == AK_TAG_STR; }

ak_map *ak_map_new(ak_kind key, bool string_keys, ak_kind val, const ak_shape *vshape) {
	ak_map *m = ak_obj_new(AK_TAG_MAP, sizeof(ak_map));
	m->h.aux = (uint16_t)(key | val << 4);
	m->h.flags = string_keys ? 1 : 0;
	m->vshape = vshape;
	return m;
}

// Steele & Vigna (2021) spectral multiplier: high 32 bits form h1 (bucket),
// independent bits 25..31 form 7-bit h2 (SIMD control tag).
static inline uint64_t mix_u64(uint64_t x) {
	x ^= x >> 32;
	return x * 0xd1342543de82ef95ull;
}

static inline uint64_t mix_u32(uint32_t x) {
	return (uint64_t)x * 0xd1342543de82ef95ull;
}

static inline uint32_t hash_h1(uint64_t mh) { return (uint32_t)(mh >> 32); }
static inline uint8_t hash_h2(uint64_t mh) { return (uint8_t)((mh >> 25) & 0x7fu); }

static inline uint64_t hash_key(const ak_map *m, ak_val k) {
	ak_kind kk = key_kind(m);
	if (kk == AK_K_INT) return mix_u64((uint64_t)k.i);
	if (kk == AK_K_REF && is_str(k)) return mix_u32(ak_str_hash(k.p));
	return mix_u64(ak_val_hash(k, kk));
}

static inline bool str_eq_fast(const ak_str *a, const ak_str *b) {
	if (a == b) return true;
	if (a->len != b->len) return false;
	if (a->hash && b->hash && a->hash != b->hash) return false;
	return a->len == 0 || memcmp(a->data, b->data, a->len) == 0;
}

static inline bool key_eq(const ak_map *m, ak_val a, ak_val b) {
	ak_kind kk = key_kind(m);
	if (kk == AK_K_INT) return a.i == b.i;
	if (kk == AK_K_REF) {
		if (a.p == b.p) return true;
		if (is_str(a) && is_str(b)) return str_eq_fast(a.p, b.p);
		return ak_val_eq(a, b, AK_K_REF);
	}
	return ak_val_eq(a, b, kk);
}

// ---- Probing & placement ----

// find_slot returns the slot index in [0, nslots) if found, or -1 if absent.
// When insert != NULL and absent, *insert receives the first empty or deleted
// slot encountered along the probe chain (or -1 if table is empty).
static AK_ALWAYS_INLINE int64_t probe_int(const ak_map *m, int64_t key, uint64_t mh, int64_t *insert) {
	if (insert) *insert = -1;
	if (AK_UNLIKELY(!m->nslots)) return -1;
	const uint8_t *ctrl = map_ctrl(m);
	const uint32_t *idx = map_idx(m);
	const ak_val *keys = m->keys;
	uint32_t mask = m->nslots - 1;
	uint8_t h2 = hash_h2(mh);
	uint32_t pos = hash_h1(mh) & mask;
	uint32_t step = 0;
	for (;;) {
		gmask_t mm = group_match(ctrl + pos, h2);
		while (mm) {
			uint32_t s = (pos + gmask_first(mm)) & mask;
			if (AK_LIKELY(keys[idx[s]].i == key)) return (int64_t)s;
			mm = gmask_next(mm);
		}
		if (insert && *insert < 0) {
			gmask_t avail = group_match_empty_or_deleted(ctrl + pos);
			if (avail) *insert = (int64_t)((pos + gmask_first(avail)) & mask);
		}
		if (AK_LIKELY(group_match_empty(ctrl + pos) != 0)) return -1;
		step += GROUP_W;
		pos = (pos + step) & mask;
	}
}

static AK_ALWAYS_INLINE int64_t probe_str(const ak_map *m, const ak_str *key, uint64_t mh, int64_t *insert) {
	if (insert) *insert = -1;
	if (AK_UNLIKELY(!m->nslots)) return -1;
	const uint8_t *ctrl = map_ctrl(m);
	const uint32_t *idx = map_idx(m);
	const ak_val *keys = m->keys;
	uint32_t mask = m->nslots - 1;
	uint8_t h2 = hash_h2(mh);
	uint32_t pos = hash_h1(mh) & mask;
	uint32_t step = 0;
	for (;;) {
		gmask_t mm = group_match(ctrl + pos, h2);
		while (mm) {
			uint32_t s = (pos + gmask_first(mm)) & mask;
			ak_val k = keys[idx[s]];
			if (AK_LIKELY(k.p == key || (is_str(k) && str_eq_fast(k.p, key)))) return (int64_t)s;
			mm = gmask_next(mm);
		}
		if (insert && *insert < 0) {
			gmask_t avail = group_match_empty_or_deleted(ctrl + pos);
			if (avail) *insert = (int64_t)((pos + gmask_first(avail)) & mask);
		}
		if (AK_LIKELY(group_match_empty(ctrl + pos) != 0)) return -1;
		step += GROUP_W;
		pos = (pos + step) & mask;
	}
}

static int64_t probe_any(const ak_map *m, ak_val key, uint64_t mh, int64_t *insert) {
	if (insert) *insert = -1;
	if (AK_UNLIKELY(!m->nslots)) return -1;
	const uint8_t *ctrl = map_ctrl(m);
	const uint32_t *idx = map_idx(m);
	uint32_t mask = m->nslots - 1;
	uint8_t h2 = hash_h2(mh);
	uint32_t pos = hash_h1(mh) & mask;
	uint32_t step = 0;
	for (;;) {
		gmask_t mm = group_match(ctrl + pos, h2);
		while (mm) {
			uint32_t s = (pos + gmask_first(mm)) & mask;
			if (key_eq(m, m->keys[idx[s]], key)) return (int64_t)s;
			mm = gmask_next(mm);
		}
		if (insert && *insert < 0) {
			gmask_t avail = group_match_empty_or_deleted(ctrl + pos);
			if (avail) *insert = (int64_t)((pos + gmask_first(avail)) & mask);
		}
		if (AK_LIKELY(group_match_empty(ctrl + pos) != 0)) return -1;
		step += GROUP_W;
		pos = (pos + step) & mask;
	}
}

static inline int64_t probe(const ak_map *m, ak_val key, uint64_t mh, int64_t *insert) {
	ak_kind kk = key_kind(m);
	if (kk == AK_K_INT) return probe_int(m, key.i, mh, insert);
	if (kk == AK_K_REF && is_str(key)) return probe_str(m, key.p, mh, insert);
	return probe_any(m, key, mh, insert);
}

// place_fresh inserts entry e with hash mh into a freshly allocated
// all-EMPTY table (no tombstones, no duplicate keys).
static inline void place_fresh(uint8_t *ctrl, uint32_t *idx, uint32_t mask, uint32_t e, uint64_t mh) {
	uint32_t pos = hash_h1(mh) & mask;
	uint32_t step = 0;
	for (;;) {
		gmask_t em = group_match_empty(ctrl + pos);
		if (AK_LIKELY(em != 0)) {
			uint32_t s = (pos + gmask_first(em)) & mask;
			set_ctrl(ctrl, mask, s, hash_h2(mh));
			idx[s] = e;
			return;
		}
		step += GROUP_W;
		pos = (pos + step) & mask;
	}
}

// reindex compacts dead entries away and rebuilds the SwissTable index
// with nslots (a power of 2 >= 16) slots.
static AK_NOINLINE void reindex(ak_map *m, uint32_t nslots) {
	if (m->live != m->len) {
		uint32_t j = 0;
		bool has_vals = m->vals != NULL;
		for (uint32_t i = 0; i < m->len; i++) {
			if (m->dead[i]) continue;
			m->keys[j] = m->keys[i];
			if (has_vals) m->vals[j] = m->vals[i];
			m->dead[j] = 0;
			j++;
		}
		m->len = j;
	}
	ak_free(m->slots);
	m->slots = alloc_swiss(nslots);
	m->nslots = nslots;
	uint8_t *ctrl = map_ctrl(m);
	uint32_t *idx = map_idx(m);
	uint32_t mask = nslots - 1;
	ak_kind kk = key_kind(m);
	if (kk == AK_K_INT) {
		for (uint32_t i = 0; i < m->len; i++) place_fresh(ctrl, idx, mask, i, mix_u64((uint64_t)m->keys[i].i));
	} else if (kk == AK_K_REF) {
		for (uint32_t i = 0; i < m->len; i++) {
			ak_val k = m->keys[i];
			uint64_t mh = is_str(k) ? mix_u32(ak_str_hash(k.p)) : mix_u64(ak_val_hash(k, AK_K_REF));
			place_fresh(ctrl, idx, mask, i, mh);
		}
	} else {
		for (uint32_t i = 0; i < m->len; i++) place_fresh(ctrl, idx, mask, i, mix_u64(ak_val_hash(m->keys[i], kk)));
	}
}

// copy_of: a new map of m's live entries, retained, in order; its index
// copied verbatim when m has no dead entries.
static ak_map *copy_of(const ak_map *m) {
	ak_kind kk = key_kind(m), vk = val_kind(m);
	ak_map *c = ak_map_new(kk, (m->h.flags & AK_MAP_STRKEYS) != 0, vk, m->vshape);
	c->h.flags = m->h.flags;
	uint32_t n = m->live;
	if (!n) return c;
	c->cap = n;
	c->keys = ak_alloc_raw(sizeof(ak_val) * n);
	c->vals = vk != AK_K_VOID ? ak_alloc_raw(sizeof(ak_val) * n) : NULL;
	c->dead = ak_alloc(n);
	uint32_t j = 0;
	for (uint32_t i = 0; i < m->len; i++) {
		if (m->dead[i]) continue;
		c->keys[j] = m->keys[i];
		ak_retain_val(c->keys[j], kk);
		if (c->vals) {
			c->vals[j] = m->vals[i];
			ak_retain_val(c->vals[j], vk);
		}
		j++;
	}
	c->len = c->live = n;
	if (m->len == m->live) {
		c->nslots = m->nslots;
		size_t sb = swiss_bytes(m->nslots);
		c->slots = ak_alloc_raw(sb);
		memcpy(c->slots, m->slots, sb);
	} else {
		uint32_t ns = GROUP_W;
		while (n > max_load(ns)) ns *= 2;
		c->nslots = ns;
		c->slots = alloc_swiss(ns);
		uint8_t *ctrl = map_ctrl(c);
		uint32_t *idx = map_idx(c);
		uint32_t mask = ns - 1;
		for (uint32_t i = 0; i < n; i++) place_fresh(ctrl, idx, mask, i, hash_key(c, c->keys[i]));
	}
	return c;
}

ak_map *ak_map_mut(ak_map **mp) {
	ak_map *m = *mp;
	if (AK_LIKELY(ak_unique(m))) return m;
	ak_map *c = copy_of(m);
	ak_release(m);
	*mp = c;
	return c;
}

bool ak_map_get(const ak_map *m, ak_val key, ak_val *out) {
	if (AK_UNLIKELY(!m->live)) return false;
	ak_kind kk = key_kind(m);
	int64_t s;
	if (kk == AK_K_INT) s = probe_int(m, key.i, mix_u64((uint64_t)key.i), NULL);
	else if (kk == AK_K_REF && is_str(key)) s = probe_str(m, key.p, mix_u32(ak_str_hash(key.p)), NULL);
	else s = probe_any(m, key, mix_u64(ak_val_hash(key, kk)), NULL);
	if (s < 0) return false;
	*out = m->vals ? m->vals[map_idx(m)[s]] : (ak_val){0};
	return true;
}

// put sets key's value (taking both references), or, when keep_old,
// keeps what key has (releasing key and v): whether key was new.
static bool put(ak_map **mp, ak_val key, ak_val v, bool keep_old) {
	ak_map *m = ak_map_mut(mp);
	ak_kind kk = key_kind(m), vk = val_kind(m);
	uint64_t mh = hash_key(m, key);
	int64_t at;
	int64_t s = probe(m, key, mh, &at);
	if (s >= 0) {
		uint32_t e = map_idx(m)[s];
		if (keep_old) {
			ak_release_val(key, kk);
			ak_release_val(v, vk);
			return false;
		}
		if (kk == AK_K_REF) {
			if (m->keys[e].p == key.p) {
				ak_release(key.p);
			} else {
				void *oldk = m->keys[e].p;
				m->keys[e] = key;
				ak_release(oldk);
			}
		} else {
			m->keys[e] = key;
		}
		if (m->vals) {
			if (vk == AK_K_REF) {
				void *oldv = m->vals[e].p;
				m->vals[e] = v;
				ak_release(oldv);
			} else {
				m->vals[e] = v;
			}
		}
		return false;
	}
	if (AK_UNLIKELY(m->len == m->cap)) {
		uint32_t c = m->cap ? m->cap * 2 : 8;
		m->keys = ak_realloc(m->keys, sizeof(ak_val) * c);
		if (vk != AK_K_VOID) m->vals = ak_realloc(m->vals, sizeof(ak_val) * c);
		m->dead = ak_realloc(m->dead, c);
		m->cap = c;
	}
	if (AK_UNLIKELY(!m->nslots || m->len >= max_load(m->nslots))) {
		uint32_t n = m->nslots ? m->nslots : GROUP_W;
		while (m->live + 1 > max_load(n)) n *= 2;
		reindex(m, n);
		at = -1;
	}
	uint32_t e = m->len++;
	m->keys[e] = key;
	if (m->vals) m->vals[e] = v;
	m->dead[e] = 0;
	m->live++;
	uint8_t *ctrl = map_ctrl(m);
	uint32_t *idx = map_idx(m);
	uint32_t mask = m->nslots - 1;
	if (AK_LIKELY(at >= 0)) {
		set_ctrl(ctrl, mask, (uint32_t)at, hash_h2(mh));
		idx[at] = e;
	} else {
		place_fresh(ctrl, idx, mask, e, mh);
	}
	return true;
}

void ak_map_set(ak_map **mp, ak_val key, ak_val v) { put(mp, key, v, false); }

bool ak_map_put_new(ak_map **mp, ak_val key, ak_val v) { return put(mp, key, v, true); }

bool ak_map_delete(ak_map **mp, ak_val key) {
	ak_map *m = *mp;
	if (!m->live) return false;
	uint64_t mh = hash_key(m, key);
	int64_t s = probe(m, key, mh, NULL);
	if (s < 0) return false;
	if (!ak_unique(m)) {
		m = ak_map_mut(mp);
		s = probe(m, key, mh, NULL);
	}
	uint8_t *ctrl = map_ctrl(m);
	uint32_t *idx = map_idx(m);
	uint32_t mask = m->nslots - 1;
	uint32_t pos = (uint32_t)s;
	uint32_t e = idx[pos];
	ak_release_val(m->keys[e], key_kind(m));
	if (m->vals) ak_release_val(m->vals[e], val_kind(m));
	m->dead[e] = 1;
	m->live--;
	// Tombstone-free erase when empty slots before and after pos ensure no
	// 16-slot probe window spanning pos can be full.
	gmask_t ea = group_match_empty(ctrl + pos);
	gmask_t eb = group_match_empty(ctrl + ((pos - GROUP_W) & mask));
	uint8_t tag = (ea && eb && gmask_first(ea) + gmask_last_dist(eb) < GROUP_W) ? (uint8_t)CTRL_EMPTY : (uint8_t)CTRL_DELETED;
	set_ctrl(ctrl, mask, pos, tag);
	return true;
}

ak_arr *ak_map_keys(const ak_map *m) {
	ak_arr *a = ak_arr_new(key_kind(m), NULL, m->live);
	a->h.flags = m->h.flags & 1;
	ak_kind kk = key_kind(m);
	for (uint32_t i = 0; i < m->len; i++) {
		if (m->dead[i]) continue;
		ak_retain_val(m->keys[i], kk);
		ak_arr_put(a, a->len++, m->keys[i]);
	}
	return a;
}

ak_arr *ak_map_values(const ak_map *m) {
	ak_kind vk = val_kind(m);
	ak_arr *a = ak_arr_new(vk, m->vshape, m->live);
	for (uint32_t i = 0; i < m->len; i++) {
		if (m->dead[i]) continue;
		ak_val v = m->vals ? m->vals[i] : (ak_val){0};
		ak_retain_val(v, vk);
		ak_arr_put(a, a->len++, v);
	}
	return a;
}

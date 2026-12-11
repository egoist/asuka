// tcode.c: load-time bytecode decoder, type specializer, and superinstruction fuser.
#include "vm/vm_int.h"
#include "rt/lib.h"

#include <stdlib.h>

static inline uint32_t bc_u32(const uint16_t *c) { return (uint32_t)c[0] | ((uint32_t)c[1] << 16); }
static inline int32_t bc_i32(const uint16_t *c) { return (int32_t)bc_u32(c); }

static inline void set_op(ak_tins *t, uint32_t top) {
#if AK_VM_TAILCALL
	t->fn = ak_vm_handlers[top];
#else
	t->op = top;
#endif
}

static inline bool is_op(const ak_tins *t, uint32_t top) {
#if AK_VM_TAILCALL
	return t->fn == ak_vm_handlers[top];
#else
	return t->op == top;
#endif
}

// Compute Hacker's Delight Fig 10-1 signed 64-bit magic multiplier for d >= 2 (non-pow2).
static ak_div_magic make_div_magic(int64_t d) {
	uint64_t ad = (uint64_t)d;
	uint64_t t = 1ULL << 63;
	uint64_t anc = t - 1 - (t % ad);
	int p = 63;
	uint64_t q1 = t / anc, r1 = t - q1 * anc;
	uint64_t q2 = t / ad, r2 = t - q2 * ad;
	uint64_t delta;
	do {
		p++;
		q1 *= 2;
		r1 *= 2;
		if (r1 >= anc) { q1++; r1 -= anc; }
		q2 *= 2;
		r2 *= 2;
		if (r2 >= ad) { q2++; r2 -= ad; }
		delta = ad - r2;
	} while (q1 < delta || (q1 == delta && r1 == 0));
	int64_t m = (int64_t)(q2 + 1);
	return (ak_div_magic){.magic = m, .divisor = d, .shift = (uint8_t)(p - 64), .add = (uint8_t)(m < 0)};
}

// Check if register 0 is a read-only borrowed reference parameter (never written,
// never mutated via CALLB/MUT, never returned directly by RET 0).
static bool can_borrow_param0(const ak_module *m, const ak_func *f) {
	if (f->nparams < 1 || f->kinds[0] != AK_K_REF) return false;
	if (f->flags & (AK_F_MUT | AK_F_ASYNC)) return false;
	if (f->native || f->resume) return false;
	for (uint32_t pc = 0; pc < f->ncode;) {
		uint16_t op = f->code[pc];
		const uint16_t *a = f->code + pc + 1;
		switch (op) {
		case AK_OP_NOP:
		case AK_OP_GSET:
		case AK_OP_JMP:
		case AK_OP_JT: case AK_OP_JF: case AK_OP_JNONE: case AK_OP_JSOME:
		case AK_OP_JLTI: case AK_OP_JLEI: case AK_OP_JEQI: case AK_OP_JNEI:
		case AK_OP_JLTIS: case AK_OP_JLEIS: case AK_OP_JGTIS: case AK_OP_JGEIS:
		case AK_OP_JEQIS: case AK_OP_JNEIS:
		case AK_OP_RET0:
		case AK_OP_VSET:
		case AK_OP_CSET:
		case AK_OP_UNTRACK: case AK_OP_RETRACK:
		case AK_OP_EFFECT: case AK_OP_RENDER: case AK_OP_CLEANUP: case AK_OP_BATCH:
		case AK_OP_YIELD:
			break;
		case AK_OP_CPUT:
		case AK_OP_CPUTP:
			if (a[1] == 0) return false;
			break;
		case AK_OP_RET:
			if (a[0] == 0) return false;
			break;
		case AK_OP_THROW:
		case AK_OP_RETHROW:
			if (a[0] == 0) return false;
			break;
		case AK_OP_CALL: {
			if (a[0] == 0) return false;
			const ak_func *g = &m->funcs[bc_u32(a + 1)];
			if ((g->flags & AK_F_MUT) && a[4] > 0 && a[3] == 0) return false;
			break;
		}
		case AK_OP_CALLB:
			if (a[0] == 0) return false;
			if (a[3] > 0 && a[2] == 0) return false; // mutating builtins may overwrite args[0]
			break;
		case AK_OP_CALLI:
			if (a[0] == 0) return false;
			if (a[4] > 0 && a[3] == 0) return false;
			break;
		case AK_OP_CALLC:
		case AK_OP_CALLU:
			if (a[0] == 0) return false;
			if (a[3] > 0 && a[2] == 0) return false;
			break;
		case AK_OP_SETF:
		case AK_OP_SETIDX:
		case AK_OP_SETIF:
		case AK_OP_MSET:
			if (a[0] == 0) return false;
			break;
		default:
			// Every other instruction writes a[0].
			if (a[0] == 0) return false;
			break;
		}
		pc += ak_op_width[op];
	}
	return true;
}

static int32_t branch_target_pc(const uint16_t *code, uint32_t pc) {
	uint16_t op = code[pc];
	const uint16_t *a = code + pc + 1;
	uint32_t next = pc + ak_op_width[op];
	switch (op) {
	case AK_OP_JMP: return (int32_t)next + bc_i32(a);
	case AK_OP_JT: case AK_OP_JF: case AK_OP_JNONE: case AK_OP_JSOME:
		return (int32_t)next + bc_i32(a + 1);
	case AK_OP_JLTI: case AK_OP_JLEI: case AK_OP_JEQI: case AK_OP_JNEI:
	case AK_OP_JLTIS: case AK_OP_JLEIS: case AK_OP_JGTIS: case AK_OP_JGEIS:
	case AK_OP_JEQIS: case AK_OP_JNEIS:
		return (int32_t)next + bc_i32(a + 2);
	case AK_OP_MGETJ:
		return (int32_t)next + bc_i32(a + 3);
	default:
		return -1;
	}
}

typedef struct {
	uint32_t tins_idx;
	uint32_t target_pc;
} t_jfix;

// Classify constant divisor d (!= 0, != -1) into pow2, magic, or slow.
static void emit_divmod_const(ak_module *m, uint32_t *mag_i, ak_tins *t, uint16_t dst, uint16_t src, int64_t d, bool is_mod) {
	t->a = dst;
	t->b = src;
	if (d > 0 && ((uint64_t)d & ((uint64_t)d - 1)) == 0 && d <= 0x40000000LL) {
		uint16_t k = 0;
		for (int64_t v = d; v > 1; v >>= 1) k++;
		set_op(t, is_mod ? AK_TOP_MODC_POW2 : AK_TOP_DIVC_POW2);
		t->c = k;
		t->imm.i = d;
	} else if (d >= 2) {
		uint32_t mi = (*mag_i)++;
		m->mags[mi] = make_div_magic(d);
		set_op(t, is_mod ? (m->mags[mi].add ? AK_TOP_MODC_MAGIC_ADD : AK_TOP_MODC_MAGIC)
		                 : (m->mags[mi].add ? AK_TOP_DIVC_MAGIC_ADD : AK_TOP_DIVC_MAGIC));
		t->imm.p = &m->mags[mi];
	} else {
		set_op(t, is_mod ? AK_TOP_MODC_SLOW : AK_TOP_DIVC_SLOW);
		t->imm.i = d;
	}
}

static bool is_j_back(uint32_t pc, uint32_t target_pc) { return target_pc <= pc; }

void ak_vm_free_tcode(ak_module *m) {
	if (!m) return;
	for (uint32_t i = 0; i < m->nfuncs; i++) {
		ak_func *f = &m->funcs[i];
		ak_free(f->tcode);
		ak_free(f->tpc);
		ak_free(f->pc_to_tins);
		if (f->orefs && f->orefs != f->refs) ak_free(f->orefs);
		f->tcode = NULL;
		f->ntcode = 0;
		f->tpc = NULL;
		f->pc_to_tins = NULL;
		f->orefs = NULL;
		f->norefs = 0;
		f->fast_flags = 0;
		f->leaf_kind = AK_LEAF_NONE;
		f->leaf_f0 = 0;
		f->leaf_f1 = 0;
		f->leaf_k = (ak_val){0};
	}
	ak_free(m->ics);
	m->ics = NULL;
	m->nics = 0;
	ak_free(m->mags);
	m->mags = NULL;
	m->nmags = 0;
}

// Detect pure inlineable leaf expressions on a 1-arg struct receiver (getters, area, etc.).
static void detect_leaf_expr(const ak_module *m, ak_func *f) {
	if (!(f->fast_flags & AK_FF_SCALAR) || f->nparams != 1 || f->kinds[0] != AK_K_REF) return;
	if (f->ret == AK_K_REF || f->ncode == 0 || f->nhandlers > 0) return;
	uint32_t pcs[8];
	uint32_t n = 0;
	for (uint32_t pc = 0; pc < f->ncode;) {
		if (n >= 7) return;
		pcs[n++] = pc;
		pc += ak_op_width[f->code[pc]];
	}
	if (n < 2) return;
	const uint16_t *c = f->code;
	// 1. GETF r1, r0, f0; RET r1
	if (n == 2 && c[pcs[0]] == AK_OP_GETF && c[pcs[1]] == AK_OP_RET) {
		const uint16_t *a0 = c + pcs[0] + 1, *a1 = c + pcs[1] + 1;
		if (a0[1] == 0 && a1[0] == a0[0] && f->kinds[a0[0]] != AK_K_REF) {
			f->leaf_kind = AK_LEAF_GETF;
			f->leaf_f0 = a0[2];
			return;
		}
	}
	// 2. KSMALL/KINT/KFLOAT r1, k; RET r1
	if (n == 2 && c[pcs[1]] == AK_OP_RET) {
		const uint16_t *a0 = c + pcs[0] + 1, *a1 = c + pcs[1] + 1;
		if (a1[0] == a0[0]) {
			if (c[pcs[0]] == AK_OP_KSMALL) {
				f->leaf_kind = AK_LEAF_CONST;
				f->leaf_k.i = (int16_t)a0[1];
				return;
			}
			if (c[pcs[0]] == AK_OP_KINT) {
				f->leaf_kind = AK_LEAF_CONST;
				f->leaf_k.i = m->ints[bc_u32(a0 + 1)];
				return;
			}
			if (c[pcs[0]] == AK_OP_KFLOAT) {
				f->leaf_kind = AK_LEAF_CONST;
				f->leaf_k.f = m->floats[bc_u32(a0 + 1)];
				return;
			}
		}
	}
	// 3. GETF r1, r0, f0; MULF r2, r1, r1; RET r2 -> KMULF_SQ with k = 1.0 (branchless unified with k*x*x!)
	if (n == 3 && c[pcs[0]] == AK_OP_GETF && c[pcs[1]] == AK_OP_MULF && c[pcs[2]] == AK_OP_RET) {
		const uint16_t *a0 = c + pcs[0] + 1, *a1 = c + pcs[1] + 1, *a2 = c + pcs[2] + 1;
		if (a0[1] == 0 && f->kinds[a0[0]] == AK_K_FLOAT &&
		    a1[1] == a0[0] && a1[2] == a0[0] && a2[0] == a1[0]) {
			f->leaf_kind = AK_LEAF_KMULF_SQ;
			f->leaf_f0 = a0[2];
			f->leaf_k.f = 1.0;
			return;
		}
	}
	// 4. GETF r1, r0, f0; GETF r2, r0, f1; MULF/ADDF r3, r1, r2; RET r3
	if (n == 4 && c[pcs[0]] == AK_OP_GETF && c[pcs[1]] == AK_OP_GETF &&
	    (c[pcs[2]] == AK_OP_MULF || c[pcs[2]] == AK_OP_ADDF) && c[pcs[3]] == AK_OP_RET) {
		const uint16_t *a0 = c + pcs[0] + 1, *a1 = c + pcs[1] + 1, *a2 = c + pcs[2] + 1, *a3 = c + pcs[3] + 1;
		if (a0[1] == 0 && a1[1] == 0 && a0[0] != a1[0] &&
		    f->kinds[a0[0]] == AK_K_FLOAT && f->kinds[a1[0]] == AK_K_FLOAT &&
		    ((a2[1] == a0[0] && a2[2] == a1[0]) || (a2[1] == a1[0] && a2[2] == a0[0])) &&
		    a3[0] == a2[0]) {
			f->leaf_kind = c[pcs[2]] == AK_OP_MULF ? AK_LEAF_MULF2 : AK_LEAF_ADDF2;
			f->leaf_f0 = a0[2];
			f->leaf_f1 = a1[2];
			return;
		}
	}
	// 5. KFLOAT rk, ci; GETF r1, r0, f0; MULF r2, rk, r1; MULF r3, r2, r1; RET r3
	if (n == 5 && c[pcs[0]] == AK_OP_KFLOAT && c[pcs[1]] == AK_OP_GETF &&
	    c[pcs[2]] == AK_OP_MULF && c[pcs[3]] == AK_OP_MULF && c[pcs[4]] == AK_OP_RET) {
		const uint16_t *a0 = c + pcs[0] + 1, *a1 = c + pcs[1] + 1, *a2 = c + pcs[2] + 1, *a3 = c + pcs[3] + 1, *a4 = c + pcs[4] + 1;
		if (a1[1] == 0 && a0[0] != a1[0] && f->kinds[a1[0]] == AK_K_FLOAT &&
		    ((a2[1] == a0[0] && a2[2] == a1[0]) || (a2[1] == a1[0] && a2[2] == a0[0])) &&
		    a2[0] != a1[0] &&
		    ((a3[1] == a2[0] && a3[2] == a1[0]) || (a3[1] == a1[0] && a3[2] == a2[0])) &&
		    a4[0] == a3[0]) {
			f->leaf_kind = AK_LEAF_KMULF_SQ;
			f->leaf_f0 = a1[2];
			f->leaf_k.f = m->floats[bc_u32(a0 + 1)];
			return;
		}
	}
}

// Exact conservative CFG liveness check: returns true iff scalar register `reg`
// cannot be read along any path starting at raw instruction `start_i` before
// being overwritten or returning. Uses `vis[raw_n]` to handle loops in O(raw_n).
static bool reg_dead_dfs(const ak_func *f, const uint32_t *pcs, uint32_t raw_n, uint32_t i, uint16_t reg, uint8_t *vis) {
	while (i < raw_n) {
		if (vis[i]) return true;
		vis[i] = 1;
		uint32_t pc = pcs[i];
		uint16_t op = f->code[pc];
		const uint16_t *a = f->code + pc + 1;
		switch (op) {
		case AK_OP_ADDF: case AK_OP_SUBF: case AK_OP_MULF: case AK_OP_DIVF:
		case AK_OP_ADDI: case AK_OP_SUBI: case AK_OP_MULI:
			if (a[1] == reg || a[2] == reg) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_IDXF:
			if (a[1] == reg || a[2] == reg) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_SETIF:
			if (a[0] == reg || a[1] == reg || a[3] == reg) return false;
			break;
		case AK_OP_KSMALL: case AK_OP_KINT: case AK_OP_KFLOAT: case AK_OP_KSTR: case AK_OP_KNONE:
			if (a[0] == reg) return true;
			break;
		case AK_OP_MOV: case AK_OP_MOVR: case AK_OP_LEN:
			if (a[1] == reg) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_CLR:
			if (a[0] == reg) return true;
			break;
		case AK_OP_ADDIK: case AK_OP_ADDIS: case AK_OP_SUBIS: case AK_OP_MULIS:
			if (a[1] == reg) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_CALL:
			if (reg >= a[3] && reg < a[3] + a[4]) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_CALLB:
			if (reg >= a[2] && reg < a[2] + a[3]) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_INTERP:
			if (reg >= a[1] && reg < a[1] + a[2]) return false;
			if (a[0] == reg) return true;
			break;
		case AK_OP_JLTI: case AK_OP_JLEI: case AK_OP_JEQI: case AK_OP_JNEI: {
			if (a[0] == reg || a[1] == reg) return false;
			int32_t tgt = branch_target_pc(f->code, pc);
			if (tgt < 0 || (uint32_t)tgt >= f->ncode) return false;
			uint32_t ti = raw_n;
			for (uint32_t k = 0; k < raw_n; k++) {
				if (pcs[k] == (uint32_t)tgt) { ti = k; break; }
			}
			if (ti >= raw_n) return false;
			if (!reg_dead_dfs(f, pcs, raw_n, ti, reg, vis)) return false;
			break;
		}
		case AK_OP_RET:
			return a[0] != reg;
		case AK_OP_RET0:
			return true;
		default:
			return false;
		}
		i++;
	}
	return true;
}

static bool reg_dead_after_at(const ak_func *f, const uint32_t *pcs, uint32_t raw_n, uint32_t start_i, uint16_t reg, int depth) {
	AK_UNUSED(depth);
	uint8_t stack_vis[512];
	uint8_t *vis = raw_n <= sizeof(stack_vis) ? stack_vis : malloc(raw_n);
	memset(vis, 0, raw_n);
	bool dead = reg_dead_dfs(f, pcs, raw_n, start_i, reg, vis);
	if (vis != stack_vis) free(vis);
	return dead;
}

// Helper to remap all pc_to_tins entries pointing to old_t1 or old_t2 onto base_t.
static void remap_tins3(uint32_t *pc_to_tins, uint32_t pc_lo, uint32_t pc_hi, uint32_t base_t) {
	for (uint32_t p = pc_lo; p <= pc_hi; p++) pc_to_tins[p] = base_t;
}

void ak_vm_prepare_module(ak_module *m) {
	if (!m || m->nfuncs == 0) return;
	// Preserve ak_alloc_count/ak_alloc_bytes: tcode is internal VM metadata.
	uint64_t ac = ak_alloc_count, ab = ak_alloc_bytes;

	ak_vm_free_tcode(m);

	ak_builtin_fn bi_sqrt = ak_builtin_find("math.sqrt");
	ak_builtin_fn bi_bytes_len = ak_builtin_find("str.bytes_len");
	ak_builtin_fn bi_arr_push = ak_builtin_find("arr.push");

	// Pass 0: compute fast_flags (AK_FF_BORROW0, AK_FF_SCALAR) and orefs for every function,
	// and count ICs and magic dividers so they can be allocated in flat arrays.
	uint32_t total_ics = 0, total_mags = 0;
	for (uint32_t fi = 0; fi < m->nfuncs; fi++) {
		ak_func *f = &m->funcs[fi];
		bool b0 = can_borrow_param0(m, f);
		if (b0) {
			f->fast_flags |= AK_FF_BORROW0;
			// Build orefs excluding r0.
			uint16_t cnt = 0;
			for (uint16_t j = 0; j < f->nrefs; j++)
				if (f->refs[j] != 0) cnt++;
			f->norefs = cnt;
			if (cnt == 0) {
				f->orefs = NULL;
			} else {
				f->orefs = ak_alloc(sizeof(uint16_t) * cnt);
				for (uint16_t j = 0, k = 0; j < f->nrefs; j++)
					if (f->refs[j] != 0) f->orefs[k++] = f->refs[j];
			}
		} else {
			f->orefs = f->refs;
			f->norefs = f->nrefs;
		}
		if (f->norefs == 0 && !(f->flags & (AK_F_MUT | AK_F_ASYNC)) && f->ncap == 0 && !f->native && !f->resume) {
			f->fast_flags |= AK_FF_SCALAR | AK_FF_TCODE_SCALAR;
			detect_leaf_expr(m, f);
		}
		for (uint32_t pc = 0; pc < f->ncode;) {
			uint16_t op = f->code[pc];
			if (op == AK_OP_CALLI) total_ics++;
			else if (op == AK_OP_DIVIS || op == AK_OP_MODIS || op == AK_OP_DIVIK || op == AK_OP_MODIK) total_mags++;
			pc += ak_op_width[op];
		}
	}

	if (total_ics) {
		m->ics = ak_alloc(sizeof(ak_ic) * total_ics);
		m->nics = total_ics;
	}
	if (total_mags) {
		m->mags = ak_alloc(sizeof(ak_div_magic) * total_mags);
		m->nmags = total_mags;
	}

	uint32_t ic_i = 0, mag_i = 0;

	// Pass 1: decode & fuse each function into f->tcode.
	for (uint32_t fi = 0; fi < m->nfuncs; fi++) {
		ak_func *f = &m->funcs[fi];
		if (f->ncode == 0) continue;

		// Count raw instructions & find all jump/handler targets.
		uint8_t *is_tgt = calloc(f->ncode, 1);
		uint32_t raw_n = 0;
		for (uint32_t pc = 0; pc < f->ncode;) {
			int32_t tpc = branch_target_pc(f->code, pc);
			if (tpc >= 0 && (uint32_t)tpc < f->ncode) is_tgt[tpc] = 1;
			raw_n++;
			pc += ak_op_width[f->code[pc]];
		}
		for (uint32_t h = 0; h < f->nhandlers; h++) {
			if (f->handlers[h].target < f->ncode) is_tgt[f->handlers[h].target] = 1;
		}

		// Collect raw instruction PCs for easy lookahead during fusion.
		uint32_t *pcs = malloc(sizeof(uint32_t) * (raw_n + 1));
		for (uint32_t pc = 0, idx = 0; pc < f->ncode; idx++) {
			pcs[idx] = pc;
			pc += ak_op_width[f->code[pc]];
		}
		pcs[raw_n] = f->ncode;

		ak_tins *tcode = ak_alloc(sizeof(ak_tins) * (raw_n + 1));
		uint32_t *tpc = ak_alloc(sizeof(uint32_t) * (raw_n + 1));
		uint32_t *pc_to_tins = ak_alloc(sizeof(uint32_t) * (f->ncode + 1));
		t_jfix *jfixes = malloc(sizeof(t_jfix) * (raw_n + 1));
		uint32_t njfix = 0;
		uint32_t tn = 0;

		bool f_scalar = (f->fast_flags & AK_FF_SCALAR) != 0;

		for (uint32_t i = 0; i < raw_n; i++) {
			uint32_t pc = pcs[i];
			uint16_t op = f->code[pc];
			const uint16_t *a = f->code + pc + 1;
			int64_t h0 = ak_vm_find_handler(f, pc);

			pc_to_tins[pc] = tn;
			tpc[tn] = pc;
			ak_tins *t = &tcode[tn];
			*t = (ak_tins){0};

			// Helper macro: can fuse instruction i+k with i?
			#define CAN_FUSE(k) (i + (k) < raw_n && !is_tgt[pcs[i + (k)]] && ak_vm_find_handler(f, pcs[i + (k)]) == h0)

			// ---- Superinstruction fusion ----

			// 1. JGEIS r, imm, ->t; RET r  (scalar function base case: fib!)
			if (op == AK_OP_JGEIS && f_scalar && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				if (f->code[pc1] == AK_OP_RET && f->code[pc1 + 1] == a[0] && f->kinds[a[0]] != AK_K_REF) {
					int32_t tgt = branch_target_pc(f->code, pc);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode) {
						set_op(t, AK_TOP_JGEIS_RET_SCALAR);
						t->a = a[0];
						t->b = a[1]; // int16_t imm
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}

			// 2. JNEIS r, imm, ->t; GGET r1, g, ref; RET r1  (at PC 0 where all owned refs are still NULL: make!)
			if (op == AK_OP_JNEIS && i == 0 && !is_tgt[0] && !(f->flags & (AK_F_MUT | AK_F_ASYNC)) && f->ncap == 0 && f->nparams == 1 && f->kinds[0] != AK_K_REF && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[1], pc2 = pcs[2];
				if (f->code[pc1] == AK_OP_GGET && f->code[pc2] == AK_OP_RET &&
				    f->code[pc1 + 4] == AK_K_REF && f->code[pc1 + 1] == f->code[pc2 + 1]) {
					int32_t tgt = branch_target_pc(f->code, pc);
					uint32_t gidx = bc_u32(f->code + pc1 + 2);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode && gidx <= 0xFFFFu) {
						set_op(t, AK_TOP_JNEIS_GGET_RET);
						t->a = a[0];
						t->b = a[1]; // int16_t imm
						t->c = (uint16_t)gidx; // global index
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						pc_to_tins[pc2] = tn;
						tn++;
						i += 2;
						continue;
					}
				}
			}

			// 3. SUBIS tmp, src, k; CALL dst, g, tmp, 1  (1-int-arg callee: fib, make!)
			if (op == AK_OP_SUBIS && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_CALL && a1[4] == 1 && a1[3] == a[0] && a1[0] != 0xFFFF) {
					const ak_func *g = &m->funcs[bc_u32(a1 + 1)];
					if ((g->fast_flags & AK_FF_SCALAR) && g->nparams == 1 && g->kinds[0] != AK_K_REF && f->kinds[a1[0]] != AK_K_REF) {
						set_op(t, AK_TOP_SUBIS_CALL1);
						t->a = a1[0]; // call dst
						t->b = a[1];  // src
						t->c = a[2];  // int16_t k
						t->d = a[0];  // tmp (also written in case live)
						t->imm.p = g;
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
					if (!(g->flags & (AK_F_MUT | AK_F_ASYNC)) && !g->native && !g->resume && g->ncap == 0 &&
					    g->nparams == 1 && g->kinds[0] != AK_K_REF) {
						set_op(t, AK_TOP_SUBIS_CALL_INT1);
						t->a = a1[0];
						t->b = a[1];
						t->c = a[2];
						t->d = a[0];
						t->imm.p = g;
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}

			// 4. ADDI dst, b, c; RET dst (scalar function: fib!)
			if (op == AK_OP_ADDI && f_scalar && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				if (f->code[pc1] == AK_OP_RET && f->code[pc1 + 1] == a[0]) {
					set_op(t, AK_TOP_ADDI_RET_SCALAR);
					t->a = a[0];
					t->b = a[1];
					t->c = a[2];
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 5. MOVR a, b; CLR b -> MOVR_MOVE (a != b, b not borrowed r0)
			if (op == AK_OP_MOVR && a[0] != a[1] && !((f->fast_flags & AK_FF_BORROW0) && a[1] == 0) && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				if (f->code[pc1] == AK_OP_CLR && f->code[pc1 + 1] == a[1]) {
					set_op(t, AK_TOP_MOVR_MOVE);
					t->a = a[0];
					t->b = a[1];
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 6. NEWS dst, s, base; CLR ... -> NEWS_MOVE (move ref fields without retain+release: trees make!)
			if (op == AK_OP_NEWS) {
				const ak_shape *s = AK_MOD_SHAPE(m, bc_u32(a + 1));
				uint16_t base = a[3];
				uint16_t mask = 0;
				uint32_t consumed = 0;
				if (s->nfields <= 16) {
					while (CAN_FUSE(1 + consumed)) {
						uint32_t pck = pcs[i + 1 + consumed];
						if (f->code[pck] != AK_OP_CLR) break;
						uint16_t cr = f->code[pck + 1];
						if (cr < base || cr >= base + s->nfields || cr == a[0]) break;
						if ((f->fast_flags & AK_FF_BORROW0) && cr == 0) break;
						uint16_t fi2 = cr - base;
						if (s->kinds[fi2] != AK_K_REF || (mask & (1u << fi2))) break;
						mask |= (uint16_t)(1u << fi2);
						consumed++;
					}
				}
				if (consumed > 0) {
					// Check if immediately followed by RET dst and ALL orefs are accounted for (trees make!).
					if (CAN_FUSE(1 + consumed) && !(f->flags & (AK_F_MUT | AK_F_ASYNC)) && f->ncap == 0) {
						uint32_t pcr = pcs[i + 1 + consumed];
						if (f->code[pcr] == AK_OP_RET && f->code[pcr + 1] == a[0]) {
							bool all_accounted = true;
							for (uint16_t j = 0; j < f->norefs; j++) {
								uint16_t r = f->orefs[j];
								if (r == a[0]) continue;
								if (r >= base && r < base + s->nfields && (mask & (1u << (r - base)))) continue;
								all_accounted = false;
								break;
							}
							if (all_accounted) {
								set_op(t, AK_TOP_NEWS_MOVE_RET);
								t->a = a[0];
								t->b = base;
								t->c = mask;
								t->imm.p = s;
								for (uint32_t k = 1; k <= consumed + 1; k++) pc_to_tins[pcs[i + k]] = tn;
								tn++;
								i += consumed + 1;
								continue;
							}
						}
					}
					set_op(t, AK_TOP_NEWS_MOVE);
					t->a = a[0];
					t->b = base;
					t->c = mask;
					t->imm.p = s;
					for (uint32_t k = 1; k <= consumed; k++) pc_to_tins[pcs[i + k]] = tn;
					tn++;
					i += consumed;
					continue;
				}
			}

			// 7. SETIDX arr, idx, val; ADDI idx, idx, step; JLEI idx, lim, ->self (sieve inner loop!)
			if (op == AK_OP_SETIDX && f->kinds[a[2]] == AK_K_BOOL && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				if (f->code[pc1] == AK_OP_ADDI && f->code[pc2] == AK_OP_JLEI &&
				    a1[0] == a[1] && a1[1] == a[1] && a2[0] == a[1] &&
				    branch_target_pc(f->code, pc2) == (int32_t)pc &&
				    a[1] != a[0] && a[1] != a[2] && a[1] != a1[2] && a[1] != a2[1]) {
					set_op(t, AK_TOP_SETIDX_BOOL_LOOP);
					t->a = a[0];  // arr
					t->b = a[1];  // idx (updated in place)
					t->c = a[2];  // val (bool)
					t->d = a1[2]; // step
					t->imm.u.k = a2[1]; // lim reg
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					tn++;
					i += 2;
					continue;
				}
			}

			// 7b. IDX tmp, arr, idx; JT/JF tmp, ->tgt (bool array scan: sieve!)
			if (op == AK_OP_IDX && f->kinds[a[0]] == AK_K_BOOL && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				uint16_t op1 = f->code[pc1];
				if ((op1 == AK_OP_JT || op1 == AK_OP_JF) && f->code[pc1 + 1] == a[0]) {
					int32_t tgt = branch_target_pc(f->code, pc1);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode) {
						set_op(t, op1 == AK_OP_JT ? AK_TOP_IDX_BOOL_JT : AK_TOP_IDX_BOOL_JF);
						t->a = a[0]; // tmp bool reg (written too)
						t->b = a[1]; // arr
						t->c = a[2]; // idx
						t->d = is_j_back(pc1, (uint32_t)tgt) ? 1 : 0;
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}

			// 8a. IDXF t1, arr, idx, fs; MULF t2, sc, t1; IDXF t3, arr, idx, fd; ADDF t3, t3, t2; SETIF arr, idx, fd, t3 (nbody position update!)
			if (op == AK_OP_IDXF && f->kinds[a[0]] == AK_K_FLOAT && CAN_FUSE(4)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2], pc3 = pcs[i + 3], pc4 = pcs[i + 4];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				const uint16_t *a3 = f->code + pc3 + 1;
				const uint16_t *a4 = f->code + pc4 + 1;
				if (f->code[pc1] == AK_OP_MULF && f->code[pc2] == AK_OP_IDXF &&
				    f->code[pc3] == AK_OP_ADDF && f->code[pc4] == AK_OP_SETIF &&
				    (a1[1] == a[0] || a1[2] == a[0]) && a1[1] != a1[2] &&
				    a2[1] == a[1] && a2[2] == a[2] && f->kinds[a2[0]] == AK_K_FLOAT &&
				    a3[0] == a2[0] && ((a3[1] == a2[0] && a3[2] == a1[0]) || (a3[1] == a1[0] && a3[2] == a2[0])) &&
				    a4[0] == a[1] && a4[1] == a[2] && a4[2] == a2[3] && a4[3] == a2[0]) {
					uint16_t sc = a1[1] == a[0] ? a1[2] : a1[1];
					if (a[0] != a[1] && a[0] != a[2] && a[0] != sc &&
					    a1[0] != a[1] && a1[0] != a[2] && a1[0] != sc &&
					    a2[0] != a[1] && a2[0] != a[2] && a2[0] != a1[0]) {
						set_op(t, AK_TOP_IDXF_FMA_SETIF_F);
						t->a = a[1];  // arr
						t->b = a[2];  // idx
						t->c = sc;    // scale
						t->d = a2[3]; // fd
						t->imm.u16[0] = a[3];  // fs
						t->imm.u16[1] = a[0];  // t1
						t->imm.u16[2] = a1[0]; // t2
						t->imm.u16[3] = a2[0]; // t3
						pc_to_tins[pc1] = tn;
						pc_to_tins[pc2] = tn;
						pc_to_tins[pc3] = tn;
						pc_to_tins[pc4] = tn;
						// Check 3-way merge into IDXF_FMA3_SETIF_F (consecutive fs & fd on same arr, idx, sc).
						if (tn >= 2 && is_op(&tcode[tn - 2], AK_TOP_IDXF_FMA_SETIF_F) &&
						    is_op(&tcode[tn - 1], AK_TOP_IDXF_FMA_SETIF_F) &&
						    !is_tgt[tpc[tn - 1]] && !is_tgt[pc] &&
						    ak_vm_find_handler(f, tpc[tn - 2]) == h0 && ak_vm_find_handler(f, tpc[tn - 1]) == h0) {
							ak_tins *p0 = &tcode[tn - 2], *p1 = &tcode[tn - 1];
							if (p0->a == t->a && p1->a == t->a && p0->b == t->b && p1->b == t->b &&
							    p0->c == t->c && p1->c == t->c &&
							    p1->d == p0->d + 1 && t->d == p0->d + 2 &&
							    p1->imm.u16[0] == p0->imm.u16[0] + 1 && t->imm.u16[0] == p0->imm.u16[0] + 2) {
								// Verify every temp reg written by p0 and p1 is overwritten by t.
								uint16_t u1 = t->imm.u16[1], u2 = t->imm.u16[2], u3 = t->imm.u16[3];
								#define IN_T(r) ((r) == u1 || (r) == u2 || (r) == u3)
								if (IN_T(p0->imm.u16[1]) && IN_T(p0->imm.u16[2]) && IN_T(p0->imm.u16[3]) &&
								    IN_T(p1->imm.u16[1]) && IN_T(p1->imm.u16[2]) && IN_T(p1->imm.u16[3])) {
									set_op(p0, AK_TOP_IDXF_FMA3_SETIF_F);
									p0->imm.u16[1] = u1;
									p0->imm.u16[2] = u2;
									p0->imm.u16[3] = u3;
									remap_tins3(pc_to_tins, tpc[tn - 1], pc4, tn - 2);
									tn -= 1;
									i += 4;
									continue;
								}
								#undef IN_T
							}
						}
						tn++;
						i += 4;
						continue;
					}
				}
			}

			// 8b. IDXF t1, arr, i, f; IDXF t2, arr, j, f; SUBF dst, t1, t2 (nbody dx/dy/dz!)
			if (op == AK_OP_IDXF && f->kinds[a[0]] == AK_K_FLOAT && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				if (f->code[pc1] == AK_OP_IDXF && f->code[pc2] == AK_OP_SUBF &&
				    a1[1] == a[1] && a1[3] == a[3] && f->kinds[a1[0]] == AK_K_FLOAT &&
				    a2[1] == a[0] && a2[2] == a1[0] &&
				    a[0] != a[1] && a[0] != a[2] && a[0] != a1[2] &&
				    a1[0] != a[1] && a1[0] != a1[2] && a[0] != a1[0]) {
					set_op(t, AK_TOP_IDXF_SUBF);
					t->a = a2[0]; // dst
					t->b = a[1];  // arr
					t->c = a[2];  // i
					t->d = a1[2]; // j
					t->imm.u.k = a[3]; // field
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					// Check 3-way merge into IDXF_SUBF3 (consecutive fields f0, f0+1, f0+2 on same arr, i, j).
					if (tn >= 2 && is_op(&tcode[tn - 2], AK_TOP_IDXF_SUBF) &&
					    is_op(&tcode[tn - 1], AK_TOP_IDXF_SUBF) &&
					    !is_tgt[tpc[tn - 1]] && !is_tgt[pc] &&
					    ak_vm_find_handler(f, tpc[tn - 2]) == h0 && ak_vm_find_handler(f, tpc[tn - 1]) == h0) {
						ak_tins *p0 = &tcode[tn - 2], *p1 = &tcode[tn - 1];
						uint16_t arr = t->b, ri = t->c, rj = t->d;
						if (p0->b == arr && p1->b == arr && p0->c == ri && p1->c == ri &&
						    p0->d == rj && p1->d == rj &&
						    p1->imm.u.k == p0->imm.u.k + 1 && t->imm.u.k == p0->imm.u.k + 2 &&
						    p0->a != arr && p0->a != ri && p0->a != rj &&
						    p1->a != arr && p1->a != ri && p1->a != rj &&
						    t->a != arr && t->a != ri && t->a != rj &&
						    p0->a != p1->a && p0->a != t->a && p1->a != t->a) {
							uint16_t d0 = p0->a, d1 = p1->a, d2 = t->a;
							uint16_t f0 = (uint16_t)p0->imm.u.k;
							set_op(p0, AK_TOP_IDXF_SUBF3);
							p0->a = arr;
							p0->b = ri;
							p0->c = rj;
							p0->d = f0;
							p0->imm.u16[0] = d0;
							p0->imm.u16[1] = d1;
							p0->imm.u16[2] = d2;
							remap_tins3(pc_to_tins, tpc[tn - 1], pc2, tn - 2);
							tn -= 1;
							i += 2;
							continue;
						}
					}
					tn++;
					i += 2;
					continue;
				}
			}

			// 9. IDXF t, arr, i, f; ADDF/SUBF t, t, delta; SETIF arr, i, f, t (nbody velocity/pos update!)
			if (op == AK_OP_IDXF && f->kinds[a[0]] == AK_K_FLOAT && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2];
				uint16_t op1 = f->code[pc1];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				if ((op1 == AK_OP_ADDF || op1 == AK_OP_SUBF) && f->code[pc2] == AK_OP_SETIF &&
				    a1[0] == a[0] && a1[1] == a[0] &&
				    a2[0] == a[1] && a2[1] == a[2] && a2[2] == a[3] && a2[3] == a[0] &&
				    a[0] != a[1] && a[0] != a[2] && a[0] != a1[2]) {
					set_op(t, op1 == AK_OP_ADDF ? AK_TOP_IDXF_ADD_SETIF_F : AK_TOP_IDXF_SUB_SETIF_F);
					t->a = a[1];  // arr
					t->b = a[2];  // idx
					t->c = a[3];  // field
					t->d = a1[2]; // delta
					t->imm.u.k = a[0]; // tmp reg (also written)
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					tn++;
					i += 2;
					continue;
				}
			}

			// 9b. IDXF t, arr, idx, f; MULF dst, t, rhs (or rhs, t) [; MOV alias, dst] (nbody!)
			if (op == AK_OP_IDXF && f->kinds[a[0]] == AK_K_FLOAT && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_MULF && (a1[1] == a[0] || a1[2] == a[0]) && a1[1] != a1[2]) {
					uint16_t rhs = a1[1] == a[0] ? a1[2] : a1[1];
					if (a[0] != a[1] && a[0] != a[2] && a[0] != rhs) {
						uint16_t alias = 0xFFFF;
						uint32_t extra = 0;
						if (CAN_FUSE(2)) {
							uint32_t pc2 = pcs[i + 2];
							const uint16_t *a2 = f->code + pc2 + 1;
							if (f->code[pc2] == AK_OP_MOV && a2[1] == a1[0] && f->kinds[a2[0]] == AK_K_FLOAT) {
								alias = a2[0];
								extra = 1;
								pc_to_tins[pc2] = tn;
							}
						}
						set_op(t, AK_TOP_IDXF_MULF);
						t->a = a1[0]; // dst
						t->b = a[1];  // arr
						t->c = a[2];  // idx
						t->d = a[3];  // field
						t->imm.u16[0] = rhs;
						t->imm.u16[1] = a[0]; // tmp
						t->imm.u16[2] = alias;
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1 + extra;
						continue;
					}
				}
			}

			// 9c. MULF t, x, y; IDXF v, arr, idx, f; SUBF/ADDF v, v, t; SETIF arr, idx, f, v (nbody velocity update!)
			if (op == AK_OP_MULF && CAN_FUSE(3)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2], pc3 = pcs[i + 3];
				uint16_t op2 = f->code[pc2];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				const uint16_t *a3 = f->code + pc3 + 1;
				if (f->code[pc1] == AK_OP_IDXF && f->kinds[a1[0]] == AK_K_FLOAT &&
				    (op2 == AK_OP_ADDF || op2 == AK_OP_SUBF) && f->code[pc3] == AK_OP_SETIF &&
				    a2[0] == a1[0] && a2[1] == a1[0] && a2[2] == a[0] &&
				    a3[0] == a1[1] && a3[1] == a1[2] && a3[2] == a1[3] && a3[3] == a1[0] &&
				    a[0] != a1[1] && a[0] != a1[2] && a1[0] != a1[1] && a1[0] != a1[2] && a1[0] != a[0]) {
					uint32_t top_single = op2 == AK_OP_ADDF ? AK_TOP_IDXF_MADD_SETIF_F : AK_TOP_IDXF_MSUB_SETIF_F;
					set_op(t, top_single);
					t->a = a1[1]; // arr
					t->b = a1[2]; // idx
					t->c = a1[3]; // field
					t->d = a[1];  // x
					t->imm.u16[0] = a[2];  // y
					t->imm.u16[1] = a[0];  // t
					t->imm.u16[2] = a1[0]; // v
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					pc_to_tins[pc3] = tn;
					// Check 3-way merge into IDXF_MADD3/MSUB3_SETIF_F (consecutive fields f0, f0+1, f0+2).
					if (tn >= 2 && is_op(&tcode[tn - 2], top_single) && is_op(&tcode[tn - 1], top_single) &&
					    !is_tgt[tpc[tn - 1]] && !is_tgt[pc] &&
					    ak_vm_find_handler(f, tpc[tn - 2]) == h0 && ak_vm_find_handler(f, tpc[tn - 1]) == h0) {
						ak_tins *p0 = &tcode[tn - 2], *p1 = &tcode[tn - 1];
						uint16_t arr = t->a, idx = t->b;
						if (p0->a == arr && p1->a == arr && p0->b == idx && p1->b == idx &&
						    p1->c == p0->c + 1 && t->c == p0->c + 2 &&
						    p1->imm.u16[0] == t->imm.u16[0]) {
							uint16_t x0 = p0->d, x1 = p1->d, x2 = t->d;
							uint16_t y0 = p0->imm.u16[0], m = p1->imm.u16[0];
							uint16_t t0 = p0->imm.u16[1], v0 = p0->imm.u16[2];
							uint16_t t1 = p1->imm.u16[1], v1 = p1->imm.u16[2];
							uint16_t t2 = t->imm.u16[1], v2 = t->imm.u16[2];
							// Ensure inputs of lanes 1 & 2 aren't clobbered by earlier lanes' temps,
							// and all intermediate temp regs are dead after lane 2.
							bool inputs_ok = (x1 != t0 && x1 != v0 && m != t0 && m != v0 &&
							                  x2 != t0 && x2 != v0 && x2 != t1 && x2 != v1 && m != t1 && m != v1);
							if (inputs_ok &&
							    (t0 == t2 || t0 == v2 || reg_dead_after_at(f, pcs, raw_n, i + 4, t0, 0)) &&
							    (v0 == t2 || v0 == v2 || reg_dead_after_at(f, pcs, raw_n, i + 4, v0, 0)) &&
							    (t1 == t2 || t1 == v2 || reg_dead_after_at(f, pcs, raw_n, i + 4, t1, 0)) &&
							    (v1 == t2 || v1 == v2 || reg_dead_after_at(f, pcs, raw_n, i + 4, v1, 0)) &&
							    reg_dead_after_at(f, pcs, raw_n, i + 4, t2, 0) &&
							    reg_dead_after_at(f, pcs, raw_n, i + 4, v2, 0)) {
								set_op(p0, op2 == AK_OP_ADDF ? AK_TOP_IDXF_MADD3_SETIF_F : AK_TOP_IDXF_MSUB3_SETIF_F);
								p0->d = m;
								p0->imm.u16[0] = x0;
								p0->imm.u16[1] = x1;
								p0->imm.u16[2] = x2;
								p0->imm.u16[3] = y0;
								remap_tins3(pc_to_tins, tpc[tn - 1], pc3, tn - 2);
								tn -= 1;
								i += 3;
								continue;
							}
						}
					}
					tn++;
					i += 3;
					continue;
				}
			}

			// 9e. MOV rA, x; MOV rB, x; CALLB dst, math.sqrt, rB, 1 (or single MOV rB, x; CALLB sqrt) (nbody!)
			if (op == AK_OP_MOV && bi_sqrt && f->kinds[a[1]] == AK_K_FLOAT && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_MOV && a1[1] == a[1] && a[0] != a[1] && a1[0] != a[1] && CAN_FUSE(2)) {
					uint32_t pc2 = pcs[i + 2];
					const uint16_t *a2 = f->code + pc2 + 1;
					if (f->code[pc2] == AK_OP_CALLB && m->builtins[a2[1]] == bi_sqrt &&
					    a2[2] == a1[0] && a2[3] == 1 && a2[0] != 0xFFFF && f->kinds[a2[0]] == AK_K_FLOAT) {
						set_op(t, AK_TOP_MOV_SQRT);
						t->a = a2[0]; // dst
						t->b = a[1];  // x
						t->c = a[0];  // copy1
						t->d = a1[0]; // copy2
						pc_to_tins[pc1] = tn;
						pc_to_tins[pc2] = tn;
						tn++;
						i += 2;
						continue;
					}
				} else if (f->code[pc1] == AK_OP_CALLB && m->builtins[a1[1]] == bi_sqrt &&
				           a1[2] == a[0] && a1[3] == 1 && a1[0] != 0xFFFF && f->kinds[a1[0]] == AK_K_FLOAT) {
					set_op(t, AK_TOP_MOV_SQRT);
					t->a = a1[0]; // dst
					t->b = a[1];  // x
					t->c = 0xFFFF;
					t->d = a[0];  // copy2
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 9d. MOV arg0, arr; MOV arr, null; CALLB _, arr.push, arg0, 2; MOV arr, arg0; MOV arg0, null; CLR arg0 [; CLR val]
			if (op == AK_OP_MOV && bi_arr_push && f->kinds[a[1]] == AK_K_REF && a[0] != a[1] && CAN_FUSE(5)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2], pc3 = pcs[i + 3], pc4 = pcs[i + 4], pc5 = pcs[i + 5];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				const uint16_t *a3 = f->code + pc3 + 1;
				const uint16_t *a4 = f->code + pc4 + 1;
				const uint16_t *a5 = f->code + pc5 + 1;
				uint16_t arg0 = a[0], arr = a[1], val = arg0 + 1;
				if (f->code[pc1] == AK_OP_MOV && a1[0] == arr && f->kinds[a1[1]] == AK_K_REF &&
				    f->code[pc2] == AK_OP_CALLB && a2[0] == 0xFFFF && m->builtins[a2[1]] == bi_arr_push &&
				    a2[2] == arg0 && a2[3] == 2 &&
				    f->code[pc3] == AK_OP_MOV && a3[0] == arr && a3[1] == arg0 &&
				    f->code[pc4] == AK_OP_MOV && a4[0] == arg0 && a4[1] == a1[1] &&
				    f->code[pc5] == AK_OP_CLR && a5[0] == arg0 &&
				    val < f->nregs && val != arr && val != arg0 && val != a1[1] &&
				    !((f->fast_flags & AK_FF_BORROW0) && (arr == 0 || arg0 == 0))) {
					bool is_ref = f->kinds[val] == AK_K_REF;
					uint16_t move_val = 0;
					uint32_t extra = 0;
					if (is_ref && CAN_FUSE(6) && f->code[pcs[i + 6]] == AK_OP_CLR && f->code[pcs[i + 6] + 1] == val &&
					    !((f->fast_flags & AK_FF_BORROW0) && val == 0)) {
						move_val = 1;
						extra = 1;
					}
					set_op(t, is_ref ? AK_TOP_ARRPUSH_REF : AK_TOP_ARRPUSH_SCALAR);
					t->a = arr;
					t->b = val;
					t->c = arg0;
					t->d = move_val;
					for (uint32_t k = 1; k <= 5 + extra; k++) pc_to_tins[pcs[i + k]] = tn;
					tn++;
					i += 5 + extra;
					continue;
				}
			}

			// 10. IDX tmp, arr, idx; CALLI dst, name, tmp, 1; CLR tmp (iface!)
			if (op == AK_OP_IDX && f->kinds[a[0]] == AK_K_REF && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_CALLI && f->code[pc2] == AK_OP_CLR &&
				    a1[4] == 1 && a1[3] == a[0] && f->code[pc2 + 1] == a[0] &&
				    a[0] != a[1] && a[0] != a[2] && a[0] != a1[0] &&
				    !((f->fast_flags & AK_FF_BORROW0) && a[0] == 0)) {
					uint32_t ici = ic_i++;
					m->ics[ici].name = m->strings[bc_u32(a1 + 1)];
					set_op(t, AK_TOP_IDX_CALLI_CLR);
					t->a = a1[0]; // call dst
					t->b = a[1];  // arr
					t->c = a[2];  // idx
					t->d = a[0];  // tmp (must be NULL if empty/error)
					t->imm.p = &m->ics[ici];
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					tn++;
					i += 2;
					continue;
				}
			}

			// 11. GETF t1, r0, f; JNONE t1, ->skip; MOVR t2, t1; CLR t1; CALL dst, g, t2, 1; CLR t2 (trees check!)
			if (op == AK_OP_GETF && (f->fast_flags & AK_FF_BORROW0) && a[1] == 0 && f->kinds[a[0]] == AK_K_REF && CAN_FUSE(5)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2], pc3 = pcs[i + 3], pc4 = pcs[i + 4], pc5 = pcs[i + 5];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				const uint16_t *a3 = f->code + pc3 + 1;
				const uint16_t *a4 = f->code + pc4 + 1;
				const uint16_t *a5 = f->code + pc5 + 1;
				if (f->code[pc1] == AK_OP_JNONE && a1[0] == a[0] &&
				    f->code[pc2] == AK_OP_MOVR && a2[1] == a[0] &&
				    f->code[pc3] == AK_OP_CLR && a3[0] == a[0] &&
				    f->code[pc4] == AK_OP_CALL && a4[4] == 1 && a4[3] == a2[0] &&
				    f->code[pc5] == AK_OP_CLR && a5[0] == a2[0] &&
				    a[0] != 0 && a2[0] != 0 && a[0] != a4[0] && a2[0] != a4[0]) {
					const ak_func *g = &m->funcs[bc_u32(a4 + 1)];
					int32_t skip_pc = branch_target_pc(f->code, pc1);
					if ((g->fast_flags & AK_FF_BORROW0) && !(g->flags & (AK_F_MUT | AK_F_ASYNC)) &&
					    !g->native && !g->resume && g->ncap == 0 && g->nparams == 1 &&
					    skip_pc >= 0 && (uint32_t)skip_pc < f->ncode) {
						// Store target jump in next slot? No: pack skip_pc in t->d? No, use 2nd slot?
						// Wait: we only need dst (a4[0]), field (a[2]), g (imm.p), AND skip_tins!
						// Put g in t->imm.p and store skip_pc in tcode[tn+1] (NO: use extra slot tn+1 for skip target)!
						// Better: t->a = dst, t->b = field, t->c = g->index (if < 65536), t->imm.t = skip target!
						if (g->index <= 0xFFFFu) {
							// Verify t2 (a2[0]) is never left dirty before this pattern:
							// check it isn't a parameter (since params might hold values).
							if (a2[0] >= f->nparams && a[0] >= f->nparams) {
								set_op(t, AK_TOP_GETF_JNONE_CALL1);
								t->a = a4[0]; // dst
								t->b = a[2];  // field
								t->c = (uint16_t)g->index;
								t->d = a[0];  // t1
								jfixes[njfix++] = (t_jfix){tn, (uint32_t)skip_pc};
								pc_to_tins[pc1] = tn;
								pc_to_tins[pc2] = tn;
								pc_to_tins[pc3] = tn;
								pc_to_tins[pc4] = tn;
								pc_to_tins[pc5] = tn;
								tn++;
								i += 5;
								continue;
							}
						}
					}
				}
			}

			// 12. MULIS tmp, b, k; ADDI dst, c, tmp (or ADDI dst, tmp, c) (loop!)
			if (op == AK_OP_MULIS && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_ADDI && (a1[1] == a[0] || a1[2] == a[0]) && a1[1] != a1[2]) {
					uint16_t other = a1[1] == a[0] ? a1[2] : a1[1];
					set_op(t, AK_TOP_MULIS_ADDI);
					t->a = a1[0]; // dst
					t->b = a[1];  // mul src
					t->c = other; // add src
					t->d = a[2];  // int16_t k
					t->imm.u.k = a[0]; // tmp (written too in case live)
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 13a. MULF t1, x1, y1; MULF t2, x2, y2; ADDF dst, t1, t2 (dot/sum-of-squares: nbody!)
			if (op == AK_OP_MULF && CAN_FUSE(2)) {
				uint32_t pc1 = pcs[i + 1], pc2 = pcs[i + 2];
				const uint16_t *a1 = f->code + pc1 + 1;
				const uint16_t *a2 = f->code + pc2 + 1;
				if (f->code[pc1] == AK_OP_MULF && f->code[pc2] == AK_OP_ADDF &&
				    a[0] != a1[1] && a[0] != a1[2] && a[0] != a1[0] &&
				    ((a2[1] == a[0] && a2[2] == a1[0]) || (a2[1] == a1[0] && a2[2] == a[0]))) {
					set_op(t, AK_TOP_MULF2_ADDF);
					t->a = a2[0]; // dst
					t->b = a[1];  // x1
					t->c = a[2];  // y1
					t->d = a1[1]; // x2
					t->imm.u16[0] = a1[2]; // y2
					t->imm.u16[1] = a[0];  // t1
					t->imm.u16[2] = a1[0]; // t2
					pc_to_tins[pc1] = tn;
					pc_to_tins[pc2] = tn;
					tn++;
					i += 2;
					continue;
				}
			}

			// 13b. MULF t, x, y; DIVF dst, num, t (nbody dt / (d2 * d)!)
			if (op == AK_OP_MULF && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_DIVF && a1[2] == a[0] && a1[1] != a[0]) {
					set_op(t, AK_TOP_MULF_DIVF);
					t->a = a1[0]; // dst
					t->b = a1[1]; // num
					t->c = a[1];  // x
					t->d = a[2];  // y
					t->imm.u16[0] = a[0]; // t
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 13c. MULF tmp, x, y; ADDF dst, acc, tmp (or ADDF dst, tmp, acc)
			if (op == AK_OP_MULF && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_ADDF && (a1[1] == a[0] || a1[2] == a[0]) && a1[1] != a1[2]) {
					uint16_t other = a1[1] == a[0] ? a1[2] : a1[1];
					set_op(t, AK_TOP_MULF_ADDF);
					t->a = a1[0]; // dst
					t->b = a[1];  // x
					t->c = a[2];  // y
					t->d = other; // acc
					t->imm.u.k = a[0]; // tmp
					pc_to_tins[pc1] = tn;
					tn++;
					i += 1;
					continue;
				}
			}

			// 14. Counted loop increments + compare-jump:
			// ADDIK a, a, k; JLTI a, lim, ->t
			if (op == AK_OP_ADDIK && a[0] == a[1] && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_JLTI && a1[0] == a[0]) {
					int32_t tgt = branch_target_pc(f->code, pc1);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode) {
						set_op(t, AK_TOP_ADDIK_JLTI);
						t->a = a[0];
						t->b = a1[1]; // lim
						t->c = a[2];  // int16_t k
						t->d = is_j_back(pc1, (uint32_t)tgt) ? 1 : 0;
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}
			// ADDIS a, a, k; JLTI/JLEI a, lim, ->t
			if (op == AK_OP_ADDIS && a[0] == a[1] && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				uint16_t op1 = f->code[pc1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if ((op1 == AK_OP_JLTI || op1 == AK_OP_JLEI) && a1[0] == a[0]) {
					int32_t tgt = branch_target_pc(f->code, pc1);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode) {
						set_op(t, op1 == AK_OP_JLTI ? AK_TOP_ADDIS_JLTI : AK_TOP_ADDIS_JLEI);
						t->a = a[0];
						t->b = a1[1];
						t->c = a[2];
						t->d = is_j_back(pc1, (uint32_t)tgt) ? 1 : 0;
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}
			// ADDI a, a, step; JLEI a, lim, ->t
			if (op == AK_OP_ADDI && a[0] == a[1] && CAN_FUSE(1)) {
				uint32_t pc1 = pcs[i + 1];
				const uint16_t *a1 = f->code + pc1 + 1;
				if (f->code[pc1] == AK_OP_JLEI && a1[0] == a[0]) {
					int32_t tgt = branch_target_pc(f->code, pc1);
					if (tgt >= 0 && (uint32_t)tgt < f->ncode) {
						set_op(t, AK_TOP_ADDI_JLEI);
						t->a = a[0];
						t->b = a[2];  // step
						t->c = a1[1]; // lim
						t->d = is_j_back(pc1, (uint32_t)tgt) ? 1 : 0;
						jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
						pc_to_tins[pc1] = tn;
						tn++;
						i += 1;
						continue;
					}
				}
			}

			#undef CAN_FUSE

			// ---- Standard single-instruction decoding & specialization ----
			switch (op) {
			case AK_OP_NOP: set_op(t, AK_TOP_NOP); break;
			case AK_OP_MOV: set_op(t, AK_TOP_MOV); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_MOVR: set_op(t, AK_TOP_MOVR); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CLR: set_op(t, AK_TOP_CLR); t->a = a[0]; break;
			case AK_OP_KINT: set_op(t, AK_TOP_KINT); t->a = a[0]; t->imm.i = m->ints[bc_u32(a + 1)]; break;
			case AK_OP_KSMALL: set_op(t, AK_TOP_KSMALL); t->a = a[0]; t->imm.i = (int16_t)a[1]; break;
			case AK_OP_KFLOAT: set_op(t, AK_TOP_KFLOAT); t->a = a[0]; t->imm.f = m->floats[bc_u32(a + 1)]; break;
			case AK_OP_KSTR: set_op(t, AK_TOP_KSTR); t->a = a[0]; t->imm.p = m->strings[bc_u32(a + 1)]; break;
			case AK_OP_KNONE: set_op(t, AK_TOP_KNONE); t->a = a[0]; break;
			case AK_OP_GGET:
				set_op(t, a[3] == AK_K_REF ? AK_TOP_GGET_REF : AK_TOP_GGET_SCALAR);
				t->a = a[0]; t->imm.u32 = bc_u32(a + 1); break;
			case AK_OP_GSET:
				set_op(t, a[3] == AK_K_REF ? AK_TOP_GSET_REF : AK_TOP_GSET_SCALAR);
				t->a = a[2]; t->imm.u32 = bc_u32(a); break;
			case AK_OP_GTAKE:
				set_op(t, AK_TOP_GTAKE); t->a = a[0]; t->imm.u32 = bc_u32(a + 1); break;

			case AK_OP_ADDI: set_op(t, AK_TOP_ADDI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_SUBI: set_op(t, AK_TOP_SUBI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MULI: set_op(t, AK_TOP_MULI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_DIVI: set_op(t, AK_TOP_DIVI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MODI: set_op(t, AK_TOP_MODI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_NEGI: set_op(t, AK_TOP_NEGI); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_WADDI: set_op(t, AK_TOP_WADDI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_WSUBI: set_op(t, AK_TOP_WSUBI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_WMULI: set_op(t, AK_TOP_WMULI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_ADDIK: set_op(t, AK_TOP_ADDIK); t->a = a[0]; t->b = a[1]; t->imm.i = (int16_t)a[2]; break;
			case AK_OP_EQI: set_op(t, AK_TOP_EQI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_NEI: set_op(t, AK_TOP_NEI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LTI: set_op(t, AK_TOP_LTI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LEI: set_op(t, AK_TOP_LEI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_BAND: set_op(t, AK_TOP_BAND); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_BOR: set_op(t, AK_TOP_BOR); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_BXOR: set_op(t, AK_TOP_BXOR); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_BNOT: set_op(t, AK_TOP_BNOT); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_SHL: set_op(t, AK_TOP_SHL); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_SHR: set_op(t, AK_TOP_SHR); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_POWI: set_op(t, AK_TOP_POWI); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;

			case AK_OP_ADDN: set_op(t, AK_TOP_ADDN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_SUBN: set_op(t, AK_TOP_SUBN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_MULN: set_op(t, AK_TOP_MULN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_DIVN: set_op(t, AK_TOP_DIVN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_MODN: set_op(t, AK_TOP_MODN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_NEGN: set_op(t, AK_TOP_NEGN); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_POWN: set_op(t, AK_TOP_POWN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_SHLN: set_op(t, AK_TOP_SHLN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_SHRN: set_op(t, AK_TOP_SHRN); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_LTU: set_op(t, AK_TOP_LTU); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LEU: set_op(t, AK_TOP_LEU); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_WRAP: set_op(t, AK_TOP_WRAP); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_CONVN: set_op(t, AK_TOP_CONVN); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_CLAMPN: set_op(t, AK_TOP_CLAMPN); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_F2N: set_op(t, AK_TOP_F2N); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_U2F: set_op(t, AK_TOP_U2F); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_ADDF: set_op(t, AK_TOP_ADDF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_SUBF: set_op(t, AK_TOP_SUBF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MULF: set_op(t, AK_TOP_MULF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_DIVF: set_op(t, AK_TOP_DIVF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MODF: set_op(t, AK_TOP_MODF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_POWF: set_op(t, AK_TOP_POWF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_NEGF: set_op(t, AK_TOP_NEGF); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_EQF: set_op(t, AK_TOP_EQF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_NEF: set_op(t, AK_TOP_NEF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LTF: set_op(t, AK_TOP_LTF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LEF: set_op(t, AK_TOP_LEF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_I2F: set_op(t, AK_TOP_I2F); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_F2I: set_op(t, AK_TOP_F2I); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_NOT: set_op(t, AK_TOP_NOT); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_EQ:
				set_op(t, a[3] == AK_K_REF ? AK_TOP_EQ_REF : a[3] == AK_K_FLOAT ? AK_TOP_EQ_FLOAT : AK_TOP_EQ_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_NE:
				set_op(t, a[3] == AK_K_REF ? AK_TOP_NE_REF : a[3] == AK_K_FLOAT ? AK_TOP_NE_FLOAT : AK_TOP_NE_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_ISNONE: set_op(t, AK_TOP_ISNONE); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_CONCAT: set_op(t, AK_TOP_CONCAT); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_TOSTR: set_op(t, AK_TOP_TOSTR); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_INTERP: set_op(t, AK_TOP_INTERP); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->imm.p = m->strings[bc_u32(a + 3)]; break;
			case AK_OP_LTS: set_op(t, AK_TOP_LTS); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;

			case AK_OP_JMP: {
				int32_t tgt = branch_target_pc(f->code, pc);
				set_op(t, is_j_back(pc, (uint32_t)tgt) ? AK_TOP_JMP_BACK : AK_TOP_JMP);
				jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
				break;
			}
			case AK_OP_JT: case AK_OP_JF: case AK_OP_JNONE: case AK_OP_JSOME: {
				int32_t tgt = branch_target_pc(f->code, pc);
				set_op(t, op == AK_OP_JT ? AK_TOP_JT : op == AK_OP_JF ? AK_TOP_JF : op == AK_OP_JNONE ? AK_TOP_JNONE : AK_TOP_JSOME);
				t->a = a[0];
				t->d = is_j_back(pc, (uint32_t)tgt) ? 1 : 0;
				jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
				break;
			}
			case AK_OP_ISSHAPE:
				set_op(t, AK_TOP_ISSHAPE); t->a = a[0]; t->b = a[1]; t->imm.p = AK_MOD_SHAPE(m, bc_u32(a + 2)); break;

			case AK_OP_CALL: {
				const ak_func *g = &m->funcs[bc_u32(a + 1)];
				t->a = a[0]; t->b = a[3]; t->c = a[4]; t->imm.p = g;
				if (g->native) {
					set_op(t, AK_TOP_CALL_NATIVE);
				} else if ((g->fast_flags & AK_FF_SCALAR) && a[4] == g->nparams) {
					if (a[4] == 1 && a[0] != 0xFFFF && f->kinds[a[0]] != AK_K_REF) set_op(t, AK_TOP_CALL_SCALAR1);
					else set_op(t, AK_TOP_CALL_SCALAR);
				} else if (!(g->flags & (AK_F_MUT | AK_F_ASYNC)) && !g->resume && g->ncap == 0 &&
				           a[4] == 1 && g->nparams == 1 && g->kinds[0] != AK_K_REF) {
					set_op(t, AK_TOP_CALL_INT1);
				} else {
					set_op(t, AK_TOP_CALL_FAST);
				}
				break;
			}
			case AK_OP_CALLC: set_op(t, AK_TOP_CALLC); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_CALLB: {
				ak_builtin_fn bf = m->builtins[a[1]];
				t->a = a[0]; t->b = a[2]; t->c = a[3]; t->imm.p = (const void *)(uintptr_t)bf;
				if (bf == bi_sqrt && a[3] == 1 && a[0] != 0xFFFF && f->kinds[a[0]] == AK_K_FLOAT) {
					set_op(t, AK_TOP_CALLB_SQRT);
				} else if (bf == bi_bytes_len && a[3] == 1 && a[0] != 0xFFFF) {
					set_op(t, AK_TOP_CALLB_BYTES_LEN);
				} else {
					set_op(t, m->bleaf[a[1]] ? AK_TOP_CALLB_LEAF : AK_TOP_CALLB_SLOW);
				}
				break;
			}
			case AK_OP_CALLI: {
				uint32_t ici = ic_i++;
				m->ics[ici].name = m->strings[bc_u32(a + 1)];
				set_op(t, AK_TOP_CALLI_IC);
				t->a = a[0]; t->b = a[3]; t->c = a[4]; t->imm.p = &m->ics[ici];
				break;
			}
			case AK_OP_RET:
				set_op(t, (f_scalar && f->kinds[a[0]] != AK_K_REF) ? AK_TOP_RET_SCALAR : AK_TOP_RET);
				t->a = a[0];
				break;
			case AK_OP_RET0: set_op(t, AK_TOP_RET0); break;
			case AK_OP_THROW: set_op(t, AK_TOP_THROW); t->a = a[0]; break;
			case AK_OP_CATCH: set_op(t, AK_TOP_CATCH); t->a = a[0]; break;
			case AK_OP_RETHROW: set_op(t, AK_TOP_RETHROW); t->a = a[0]; break;

			case AK_OP_CLOS: set_op(t, AK_TOP_CLOS); t->a = a[0]; t->b = a[3]; t->c = a[4]; t->imm.p = &m->funcs[bc_u32(a + 1)]; break;
			case AK_OP_CAP:
				set_op(t, f->capkinds[a[1]] == AK_K_REF ? AK_TOP_CAP_REF : AK_TOP_CAP_SCALAR);
				t->a = a[0]; t->b = a[1]; break;
			case AK_OP_VBOX: set_op(t, AK_TOP_VBOX); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_VGET:
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_VGET_REF : AK_TOP_VGET_SCALAR);
				t->a = a[0]; t->b = a[1]; break;
			case AK_OP_VSET:
				set_op(t, f->kinds[a[1]] == AK_K_REF ? AK_TOP_VSET_REF : AK_TOP_VSET_SCALAR);
				t->a = a[0]; t->b = a[1]; break;
			case AK_OP_VTAKE: set_op(t, AK_TOP_VTAKE); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_NEWS: set_op(t, AK_TOP_NEWS); t->a = a[0]; t->b = a[3]; t->imm.p = AK_MOD_SHAPE(m, bc_u32(a + 1)); break;
			case AK_OP_GETF:
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_GETF_REF : AK_TOP_GETF_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_SETF:
				set_op(t, f->kinds[a[2]] == AK_K_REF ? AK_TOP_SETF_REF : AK_TOP_SETF_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_NEWE: set_op(t, AK_TOP_NEWE); t->a = a[0]; t->b = a[3]; t->c = a[4]; t->imm.p = AK_MOD_SHAPE(m, bc_u32(a + 1)); break;
			case AK_OP_ECASE: set_op(t, AK_TOP_ECASE); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_GETP:
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_GETP_REF : AK_TOP_GETP_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_BOX: set_op(t, AK_TOP_BOX); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_UNBOX: set_op(t, AK_TOP_UNBOX); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_NEWA: {
				uint32_t s = bc_u32(a + 2);
				set_op(t, AK_TOP_NEWA);
				t->a = a[0]; t->b = a[1]; t->c = a[4]; t->d = a[5];
				t->imm.p = s == 0xFFFFFFFFu ? NULL : AK_MOD_SHAPE(m, s);
				break;
			}
			case AK_OP_IDX:
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_IDX_REF : f->kinds[a[0]] == AK_K_BOOL ? AK_TOP_IDX_BOOL : AK_TOP_IDX_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_SETIDX:
				set_op(t, f->kinds[a[2]] == AK_K_REF ? AK_TOP_SETIDX_REF : f->kinds[a[2]] == AK_K_BOOL ? AK_TOP_SETIDX_BOOL : AK_TOP_SETIDX_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_LEN: set_op(t, AK_TOP_LEN); t->a = a[0]; t->b = a[1]; break;

			case AK_OP_NEWM: set_op(t, AK_TOP_NEWM); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; t->imm.u32 = a[4]; break;
			case AK_OP_MGET: set_op(t, AK_TOP_MGET); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MSET: set_op(t, AK_TOP_MSET); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MGETJ: {
				int32_t tgt = branch_target_pc(f->code, pc);
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_MGETJ_REF : AK_TOP_MGETJ_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2];
				t->d = is_j_back(pc, (uint32_t)tgt) ? 1 : 0;
				jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
				break;
			}

			case AK_OP_CELL: set_op(t, AK_TOP_CELL); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_CELLK: set_op(t, AK_TOP_CELLK); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->imm.p = m->strings[bc_u32(a + 3)]; break;
			case AK_OP_FOLLOWK: set_op(t, AK_TOP_FOLLOWK); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[5]; t->imm.p = m->strings[bc_u32(a + 3)]; break;
			case AK_OP_CGET: set_op(t, AK_TOP_CGET); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CPEEK: set_op(t, AK_TOP_CPEEK); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CSET: set_op(t, AK_TOP_CSET); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CTAKE: set_op(t, AK_TOP_CTAKE); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CPUT: set_op(t, AK_TOP_CPUT); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_CPATH: set_op(t, AK_TOP_CPATH); t->a = a[0]; t->b = a[1]; t->c = a[4]; t->imm.p = m->strings[bc_u32(a + 2)]; break;
			case AK_OP_CLEN: set_op(t, AK_TOP_CLEN); t->a = a[0]; t->b = a[1]; t->c = a[4]; t->imm.p = m->strings[bc_u32(a + 2)]; break;
			case AK_OP_CPUTP: set_op(t, AK_TOP_CPUTP); t->a = a[0]; t->b = a[1]; t->c = a[4]; t->imm.p = m->strings[bc_u32(a + 2)]; break;
			case AK_OP_MEMO: set_op(t, AK_TOP_MEMO); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_MREAD: set_op(t, AK_TOP_MREAD); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_ACCV: set_op(t, AK_TOP_ACCV); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_ACCF: set_op(t, AK_TOP_ACCF); t->a = a[0]; t->b = a[1]; t->c = a[2]; break;
			case AK_OP_ACCC: set_op(t, AK_TOP_ACCC); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_AGET: set_op(t, AK_TOP_AGET); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_ACCP: set_op(t, AK_TOP_ACCP); t->a = a[0]; t->b = a[1]; t->c = a[4]; t->d = a[5]; t->imm.p = m->strings[bc_u32(a + 2)]; break;
			case AK_OP_AGETP: set_op(t, AK_TOP_AGETP); t->a = a[0]; t->b = a[1]; t->c = a[4]; t->imm.p = m->strings[bc_u32(a + 2)]; break;
			case AK_OP_CALLU: set_op(t, AK_TOP_CALLU); t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_UNTRACK: set_op(t, AK_TOP_UNTRACK); break;
			case AK_OP_RETRACK: set_op(t, AK_TOP_RETRACK); t->a = a[0]; break;
			case AK_OP_EFFECT: set_op(t, AK_TOP_EFFECT); t->a = a[0]; break;
			case AK_OP_RENDER: set_op(t, AK_TOP_RENDER); t->a = a[0]; break;
			case AK_OP_CLEANUP: set_op(t, AK_TOP_CLEANUP); t->a = a[0]; break;
			case AK_OP_BATCH: set_op(t, AK_TOP_BATCH); t->a = a[0]; break;
			case AK_OP_TASK: set_op(t, AK_TOP_TASK); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_AWAIT: set_op(t, AK_TOP_AWAIT); t->a = a[0]; t->b = a[1]; break;
			case AK_OP_YIELD: set_op(t, AK_TOP_YIELD); break;

			case AK_OP_ADDIS: set_op(t, AK_TOP_ADDIS); t->a = a[0]; t->b = a[1]; t->imm.i = (int16_t)a[2]; break;
			case AK_OP_SUBIS: set_op(t, AK_TOP_SUBIS); t->a = a[0]; t->b = a[1]; t->imm.i = (int16_t)a[2]; break;
			case AK_OP_MULIS: set_op(t, AK_TOP_MULIS); t->a = a[0]; t->b = a[1]; t->imm.i = (int16_t)a[2]; break;
			case AK_OP_DIVIS: emit_divmod_const(m, &mag_i, t, a[0], a[1], (int16_t)a[2], false); break;
			case AK_OP_MODIS: emit_divmod_const(m, &mag_i, t, a[0], a[1], (int16_t)a[2], true); break;
			case AK_OP_DIVIK: emit_divmod_const(m, &mag_i, t, a[0], a[1], m->ints[bc_u32(a + 2)], false); break;
			case AK_OP_MODIK: emit_divmod_const(m, &mag_i, t, a[0], a[1], m->ints[bc_u32(a + 2)], true); break;

			case AK_OP_JLTI: case AK_OP_JLEI: case AK_OP_JEQI: case AK_OP_JNEI: {
				int32_t tgt = branch_target_pc(f->code, pc);
				set_op(t, op == AK_OP_JLTI ? AK_TOP_JLTI : op == AK_OP_JLEI ? AK_TOP_JLEI : op == AK_OP_JEQI ? AK_TOP_JEQI : AK_TOP_JNEI);
				t->a = a[0]; t->b = a[1];
				t->d = is_j_back(pc, (uint32_t)tgt) ? 1 : 0;
				jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
				break;
			}
			case AK_OP_JLTIS: case AK_OP_JLEIS: case AK_OP_JGTIS: case AK_OP_JGEIS:
			case AK_OP_JEQIS: case AK_OP_JNEIS: {
				int32_t tgt = branch_target_pc(f->code, pc);
				set_op(t, op == AK_OP_JLTIS ? AK_TOP_JLTIS : op == AK_OP_JLEIS ? AK_TOP_JLEIS :
				          op == AK_OP_JGTIS ? AK_TOP_JGTIS : op == AK_OP_JGEIS ? AK_TOP_JGEIS :
				          op == AK_OP_JEQIS ? AK_TOP_JEQIS : AK_TOP_JNEIS);
				t->a = a[0]; t->b = a[1]; // int16_t imm
				t->d = is_j_back(pc, (uint32_t)tgt) ? 1 : 0;
				jfixes[njfix++] = (t_jfix){tn, (uint32_t)tgt};
				break;
			}
			case AK_OP_IDXF:
				set_op(t, f->kinds[a[0]] == AK_K_REF ? AK_TOP_IDXF_REF : AK_TOP_IDXF_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			case AK_OP_SETIF:
				set_op(t, f->kinds[a[3]] == AK_K_REF ? AK_TOP_SETIF_REF : AK_TOP_SETIF_SCALAR);
				t->a = a[0]; t->b = a[1]; t->c = a[2]; t->d = a[3]; break;
			default:
				set_op(t, AK_TOP_NOP);
				break;
			}
			tn++;
		}
		// Sentinel tpc at end (for fr->pc == f->ncode).
		tpc[tn] = f->ncode;
		pc_to_tins[f->ncode] = tn;

		// Patch all direct jump targets.
		for (uint32_t j = 0; j < njfix; j++) {
			uint32_t target_pc = jfixes[j].target_pc;
			tcode[jfixes[j].tins_idx].imm.t = &tcode[pc_to_tins[target_pc]];
		}

		// Post-patch loop-scan fusion: IDX_BOOL_JT tmp, arr, idx -> (ADDIS_JLEI idx, lim, 1 -> self).
		for (uint32_t k = 0; k < tn; k++) {
			ak_tins *t0 = &tcode[k];
			if (!is_op(t0, AK_TOP_IDX_BOOL_JT)) continue;
			const ak_tins *t1 = t0->imm.t;
			if (!t1 || t1 < tcode || t1 >= tcode + tn) continue;
			if (is_op(t1, AK_TOP_ADDIS_JLEI) && t1->a == t0->c && (int16_t)t1->c == 1 && t1->imm.t == t0 &&
			    t1->a != t0->a && t1->a != t0->b && t1->b != t0->a && t1->b != t0->b &&
			    ak_vm_find_handler(f, tpc[k]) == ak_vm_find_handler(f, tpc[(size_t)(t1 - tcode)])) {
				set_op(t0, AK_TOP_IDX_BOOL_SCAN_T);
				t0->d = t1->b; // lim reg
			}
		}

		f->tcode = tcode;
		f->ntcode = tn;
		f->tpc = tpc;
		f->pc_to_tins = pc_to_tins;

		// Post-fusion pass: detect AK_FF_TCODE_SCALAR (tcode writes zero owned refs,
		// and zero owned refs are parameters, e.g. trees check!).
		if (!(f->fast_flags & AK_FF_TCODE_SCALAR) && !(f->flags & (AK_F_MUT | AK_F_ASYNC)) &&
		    f->ncap == 0 && !f->native && !f->resume && f->nhandlers == 0) {
			bool tcode_scalar = true;
			for (uint16_t j = 0; j < f->norefs; j++) {
				if (f->orefs[j] < f->nparams) { tcode_scalar = false; break; }
			}
			for (uint32_t k = 0; k < tn && tcode_scalar; k++) {
				const ak_tins *ti = &tcode[k];
				// Allowed ops that never write any owned ref register:
				if (is_op(ti, AK_TOP_KSMALL) || is_op(ti, AK_TOP_KINT) || is_op(ti, AK_TOP_KFLOAT) ||
				    is_op(ti, AK_TOP_MOV) || is_op(ti, AK_TOP_ADDI) || is_op(ti, AK_TOP_SUBI) ||
				    is_op(ti, AK_TOP_MULI) || is_op(ti, AK_TOP_ADDIS) || is_op(ti, AK_TOP_SUBIS) ||
				    is_op(ti, AK_TOP_MULIS) || is_op(ti, AK_TOP_ADDIK) ||
				    is_op(ti, AK_TOP_ADDF) || is_op(ti, AK_TOP_SUBF) || is_op(ti, AK_TOP_MULF) || is_op(ti, AK_TOP_DIVF) ||
				    is_op(ti, AK_TOP_JMP) || is_op(ti, AK_TOP_JMP_BACK) ||
				    is_op(ti, AK_TOP_JT) || is_op(ti, AK_TOP_JF) ||
				    is_op(ti, AK_TOP_JLTI) || is_op(ti, AK_TOP_JLEI) || is_op(ti, AK_TOP_JEQI) || is_op(ti, AK_TOP_JNEI) ||
				    is_op(ti, AK_TOP_JLTIS) || is_op(ti, AK_TOP_JLEIS) || is_op(ti, AK_TOP_JGTIS) || is_op(ti, AK_TOP_JGEIS) ||
				    is_op(ti, AK_TOP_JEQIS) || is_op(ti, AK_TOP_JNEIS) ||
				    is_op(ti, AK_TOP_GETF_SCALAR) || is_op(ti, AK_TOP_IDX_SCALAR) || is_op(ti, AK_TOP_IDX_BOOL) ||
				    is_op(ti, AK_TOP_IDX_BOOL_JT) || is_op(ti, AK_TOP_IDX_BOOL_JF) ||
				    is_op(ti, AK_TOP_RET) || is_op(ti, AK_TOP_RET_SCALAR) || is_op(ti, AK_TOP_RET0) ||
				    is_op(ti, AK_TOP_GETF_JNONE_CALL1)) {
					// Ensure dst is not a ref register (for ops that write ti->a).
					if (is_op(ti, AK_TOP_GETF_JNONE_CALL1)) {
						if (ti->a != 0xFFFF && f->kinds[ti->a] == AK_K_REF) { tcode_scalar = false; break; }
					} else if (is_op(ti, AK_TOP_RET)) {
						if (f->kinds[ti->a] == AK_K_REF) { tcode_scalar = false; break; }
					} else if (is_op(ti, AK_TOP_MOV)) {
						if (f->kinds[ti->a] == AK_K_REF) { tcode_scalar = false; break; }
					}
					continue;
				}
				tcode_scalar = false;
				break;
			}
			if (tcode_scalar) {
				f->fast_flags |= AK_FF_TCODE_SCALAR;
				for (uint32_t k = 0; k < tn; k++) {
					if (is_op(&tcode[k], AK_TOP_GETF_JNONE_CALL1)) {
						tcode[k].d = 0xFFFF; // orefs never written by tcode
					} else if (is_op(&tcode[k], AK_TOP_RET)) {
						set_op(&tcode[k], AK_TOP_RET_SCALAR);
					}
				}
				// Upgrade ADDI r, b, c; RET_SCALAR r in place to ADDI_RET_SCALAR!
				for (uint32_t k = 0; k + 1 < tn; k++) {
					if (is_op(&tcode[k], AK_TOP_ADDI) && is_op(&tcode[k + 1], AK_TOP_RET_SCALAR) &&
					    tcode[k].a == tcode[k + 1].a) {
						set_op(&tcode[k], AK_TOP_ADDI_RET_SCALAR);
					}
				}
			}
		}

		free(is_tgt);
		free(pcs);
		free(jfixes);
	}

	ak_alloc_count = ac;
	ak_alloc_bytes = ab;
}

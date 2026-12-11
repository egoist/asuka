// interp_fast.h: direct-threaded interpreter for pre-decoded ak_tins bytecode.
//
// Included by interp.c. Compiles in two modes from the exact same handler code:
//   - AK_VM_TAILCALL == 1 (Clang / Apple Clang on iOS & macOS / Android NDK /
//     GCC 15+): each opcode is its own static function dispatched via
//     __attribute__((musttail)), keeping (ip, R, co, fr, out) in registers
//     with zero cross-handler register spilling.
//   - AK_VM_TAILCALL == 0 (wasm32, Fil-C, -DAK_VM_SWITCH, other compilers):
//     switch loop over ip->op using the exact same ak_tins & superinstructions.
//
// Zero JIT, zero executable memory: 100% pure C17, iOS-safe, 32-bit clean.

// Resolve bytecode PC for a frame (whether saved via fast ret_ip or bytecode pc).
static inline uint32_t fast_frame_pc(const ak_frame *fr) {
	if (fr->ret_ip && fr->fn->tcode) {
		size_t idx = (size_t)(fr->ret_ip - fr->fn->tcode);
		if (idx <= fr->fn->ntcode) return fr->fn->tpc[idx];
	}
	return fr->pc;
}

static inline uint32_t fast_frame_callpc(const ak_frame *fr) {
	if (fr->ret_ip && fr->fn->tcode) {
		size_t idx = (size_t)(fr->ret_ip - fr->fn->tcode);
		if (idx > 0 && idx <= fr->fn->ntcode) return fr->fn->tpc[idx - 1];
	}
	return fr->callpc;
}

static inline uint32_t fast_ip_pc(const ak_frame *fr, const ak_tins *ip) {
	return fr->fn->tpc[(size_t)(ip - fr->fn->tcode)];
}

// Signed 64-bit magic division/modulo (precomputed in tcode.c; branchless split).
static inline int64_t fast_div_magic_noadd(int64_t n, const ak_div_magic *mg) {
#if defined(__SIZEOF_INT128__)
	int64_t q = (int64_t)(((__int128)n * (__int128)mg->magic) >> 64);
	q >>= mg->shift;
	q += (int64_t)((uint64_t)n >> 63);
	return q;
#else
	return n / mg->divisor;
#endif
}

static inline int64_t fast_div_magic_add(int64_t n, const ak_div_magic *mg) {
#if defined(__SIZEOF_INT128__)
	int64_t q = (int64_t)(((__int128)n * (__int128)mg->magic) >> 64);
	q += n;
	q >>= mg->shift;
	q += (int64_t)((uint64_t)n >> 63);
	return q;
#else
	return n / mg->divisor;
#endif
}

static inline int64_t fast_mod_magic_noadd(int64_t n, const ak_div_magic *mg) {
#if defined(__SIZEOF_INT128__)
	return n - fast_div_magic_noadd(n, mg) * mg->divisor;
#else
	return n % mg->divisor;
#endif
}

static inline int64_t fast_mod_magic_add(int64_t n, const ak_div_magic *mg) {
#if defined(__SIZEOF_INT128__)
	return n - fast_div_magic_add(n, mg) * mg->divisor;
#else
	return n % mg->divisor;
#endif
}

// Inline evaluation of pure 1-arg ref-receiver leaf functions (detected by tcode.c).
// AK_LEAF_KMULF_SQ handles both x*x (leaf_k=1.0) and k*x*x with zero indirect jump!
static AK_ALWAYS_INLINE ak_val fast_eval_leaf(const ak_func *g, const void *obj) {
	const ak_struct *s = (const ak_struct *)obj;
	if (AK_LIKELY(g->leaf_kind == AK_LEAF_KMULF_SQ)) {
		double x = s->f[g->leaf_f0].f;
		return (ak_val){.f = g->leaf_k.f * x * x};
	}
	if (AK_LIKELY(g->leaf_kind == AK_LEAF_GETF)) return s->f[g->leaf_f0];
	if (g->leaf_kind == AK_LEAF_MULF2) return (ak_val){.f = s->f[g->leaf_f0].f * s->f[g->leaf_f1].f};
	if (g->leaf_kind == AK_LEAF_ADDF2) return (ak_val){.f = s->f[g->leaf_f0].f + s->f[g->leaf_f1].f};
	return g->leaf_k;
}

// 2-slot lock-free inline cache lookup for CALLI.
static AK_NOINLINE const ak_func *ic_miss(ak_ic *ic, void *obj) {
	const ak_func *g = ak_vm_method(obj, ic->name);
	if (!g) ak_panic("vm: no method %s", ic->name->data);
	const ak_obj *o = obj;
	const ak_shape *s = NULL;
	if (o && o->tag == AK_TAG_STRUCT) s = ((const ak_struct *)o)->shape;
	else if (o && o->tag == AK_TAG_ENUM) s = ((const ak_enum *)o)->shape;
	if (s && s != (const ak_shape *)(uintptr_t)1) {
		for (int i = 0; i < 2; i++) {
			const ak_shape *cur = atomic_load_explicit(&ic->shape[i], memory_order_acquire);
			if (cur == s) break;
			if (cur == NULL) {
				const ak_shape *expected = NULL;
				const ak_shape *busy = (const ak_shape *)(uintptr_t)1;
				if (atomic_compare_exchange_strong_explicit(&ic->shape[i], &expected, busy, memory_order_acq_rel, memory_order_relaxed)) {
					ic->fn[i] = g;
					atomic_store_explicit(&ic->shape[i], s, memory_order_release);
				}
				break;
			}
		}
	}
	return g;
}

static inline const ak_func *ic_lookup(ak_ic *ic, void *obj) {
	if (AK_LIKELY(obj != NULL)) {
		const ak_obj *o = obj;
		if (AK_LIKELY(o->tag == AK_TAG_STRUCT || o->tag == AK_TAG_ENUM)) {
			const ak_shape *s = ((const ak_struct *)o)->shape;
			if (AK_LIKELY(atomic_load_explicit(&ic->shape[0], memory_order_acquire) == s)) return ic->fn[0];
			if (AK_LIKELY(atomic_load_explicit(&ic->shape[1], memory_order_acquire) == s)) return ic->fn[1];
		}
	}
	return ic_miss(ic, obj);
}

// Sync all frames' bytecode pc, callpc, and tscalar orefs (cold path: before
// switching to debugger/profiler, throwing with debugger active, or traceback).
static AK_NOINLINE void fast_sync_frames(ak_co *co) {
	for (uint32_t i = 0; i < co->nframes; i++) {
		ak_frame *f = &co->frames[i];
		if (f->tscalar) {
			ak_val *fR = co->regs + f->base;
			for (uint32_t j = 0; j < f->fn->norefs; j++) fR[f->fn->orefs[j]].p = NULL;
			f->tscalar = 0;
		}
		if (f->ret_ip && f->fn->tcode) {
			f->pc = fast_frame_pc(f);
			if (i + 1 < co->nframes && !co->frames[i + 1].boundary) {
				co->frames[i + 1].callpc = fast_frame_callpc(f);
			}
			f->ret_ip = NULL;
		}
	}
}

typedef struct {
	int status;
	const ak_tins *ip;
	ak_val *R;
	ak_frame *fr;
} ak_fast_res;

// Fast unwind helper (cold path): handles thrown error from instruction at `ip`
// (or from a callee if `is_thrown` is false). Returns status == -1 with
// (ip, R, fr) to continue executing, or status >= 0 (AK_RUN_*) to leave.
static AK_NOINLINE ak_fast_res fast_unwind(ak_co *co, ak_frame *fr, const ak_tins *ip, bool is_thrown) {
	const ak_func *F = fr->fn;
	uint32_t ipc = fast_ip_pc(fr, ip);
	if (is_thrown) {
		fast_sync_frames(co);
		fr = &co->frames[co->nframes - 1];
		fr->pc = ipc + 1;
		fr->ret_ip = NULL;
		if (ak_retrace_hook) ak_retrace_hook();
	}
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_exc, memory_order_relaxed))) {
		fast_sync_frames(co);
		ak_dbg_thrown(co, ipc, false);
		fr = &co->frames[co->nframes - 1];
		F = fr->fn;
	}
#endif
	{
		int64_t h = ak_vm_find_handler(F, ipc);
		if (h >= 0) {
#if AK_VM_DEBUGGER
			if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
				fr->pc = (uint32_t)h;
				fr->ret_ip = NULL;
				return (ak_fast_res){.status = AK_RUN_PUSHED};
			}
#endif
			return (ak_fast_res){.status = -1, .ip = F->tcode + F->pc_to_tins[h], .R = co->regs + fr->base, .fr = fr};
		}
	}
	for (;;) {
		bool boundary = fr->boundary;
		uint32_t callpc = fr->callpc;
		ak_vm_retrack(co, fr->udepth);
		ak_vm_pop(co, -1);
		if (boundary || co->nframes == 0) {
			*co->out = (ak_val){0};
			return (ak_fast_res){.status = AK_RUN_RET};
		}
		fr = &co->frames[co->nframes - 1];
		F = fr->fn;
		if (F->resume) return (ak_fast_res){.status = AK_RUN_PUSHED};
		// Prefer ret_ip's callpc when caller was running in fast threaded mode.
		if (fr->ret_ip && F->tcode) {
			callpc = fast_frame_callpc(fr);
			fr->ret_ip = NULL;
		}
		int64_t h = ak_vm_find_handler(F, callpc);
		if (h >= 0) {
#if AK_VM_DEBUGGER
			if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
				fr->pc = (uint32_t)h;
				fr->ret_ip = NULL;
				return (ak_fast_res){.status = AK_RUN_PUSHED};
			}
#endif
			return (ak_fast_res){.status = -1, .ip = F->tcode + F->pc_to_tins[h], .R = co->regs + fr->base, .fr = fr};
		}
	}
}

// Fast rethrow unwind: skips current frame's handlers, unwinds to callers.
static AK_NOINLINE ak_fast_res fast_rethrow(ak_co *co, ak_frame *fr, const ak_tins *ip) {
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_exc, memory_order_relaxed))) {
		fast_sync_frames(co);
		ak_dbg_thrown(co, fast_ip_pc(fr, ip), true);
		fr = &co->frames[co->nframes - 1];
	}
#else
	AK_UNUSED(ip);
#endif
	for (;;) {
		bool boundary = fr->boundary;
		uint32_t callpc = fr->callpc;
		ak_vm_retrack(co, fr->udepth);
		ak_vm_pop(co, -1);
		if (boundary || co->nframes == 0) {
			*co->out = (ak_val){0};
			return (ak_fast_res){.status = AK_RUN_RET};
		}
		fr = &co->frames[co->nframes - 1];
		const ak_func *F = fr->fn;
		if (F->resume) return (ak_fast_res){.status = AK_RUN_PUSHED};
		if (fr->ret_ip && F->tcode) {
			callpc = fast_frame_callpc(fr);
			fr->ret_ip = NULL;
		}
		int64_t h = ak_vm_find_handler(F, callpc);
		if (h >= 0) {
#if AK_VM_DEBUGGER
			if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
				fr->pc = (uint32_t)h;
				fr->ret_ip = NULL;
				return (ak_fast_res){.status = AK_RUN_PUSHED};
			}
#endif
			return (ak_fast_res){.status = -1, .ip = F->tcode + F->pc_to_tins[h], .R = co->regs + fr->base, .fr = fr};
		}
	}
}

// Out-of-line helpers for ops whose C helpers take local variable addresses
// (keeps hot tail-call handlers completely free of stack slots).
static AK_NOINLINE bool fast_muln(ak_val *R, uint16_t dst, uint16_t b, uint16_t c, uint16_t d) {
	return ak_op_muln(R, dst, b, c, d);
}
static AK_NOINLINE bool fast_shiftn(ak_val *R, uint16_t dst, uint16_t b, uint16_t c, uint16_t d, bool right) {
	return ak_op_shiftn(R, dst, b, c, d, right);
}
static AK_NOINLINE void *fast_mget(const ak_map *m, ak_val key) {
	return ak_op_mget(m, key);
}
static AK_NOINLINE ak_map *fast_mset(ak_map *m, ak_val key, ak_val val) {
	ak_mset(&m, key, val);
	return m;
}
typedef struct {
	ak_val v;
	bool found;
} ak_mgetj_res;
static AK_NOINLINE ak_mgetj_res fast_mgetj(const ak_map *m, ak_val key) {
	ak_mgetj_res r = {0};
	r.found = ak_map_get(m, key, &r.v);
	return r;
}

// Inline fast push for general bytecode calls (used by CALL_FAST, CALLC, CALLI_IC).
static AK_ALWAYS_INLINE ak_frame *push_fast_t(ak_co *co, ak_frame *caller, const ak_tins *ret_ip, const ak_func *f, ak_closure *clos, const ak_val *args, uint32_t nargs, uint16_t dst) {
	uint32_t base = co->top, nf = co->nframes;
	if (AK_UNLIKELY(AK_STRESS || nf >= co->fcap || nf >= MAX_FRAMES || nargs != f->nparams || (f->flags & AK_F_MUT) || base + f->nregs >= co->cap)) return NULL;
	caller->ret_ip = ret_ip;
	ak_val *nR = co->regs + base;
	const uint16_t *orefs = f->orefs;
	for (uint32_t j = 0, n = f->norefs; j < n; j++) nR[orefs[j]].p = NULL;
	uint32_t i = 0;
	if ((f->fast_flags & AK_FF_BORROW0) && nargs > 0) {
		nR[0] = args[0];
		i = 1;
	}
	const uint8_t *k = f->kinds;
	for (; i < nargs; i++) {
		nR[i] = args[i];
		ak_retain_val(nR[i], (ak_kind)k[i]);
	}
	co->top = base + f->nregs;
	if (clos) ak_retain(clos);
	ak_frame *nfr = &co->frames[nf];
	co->nframes = nf + 1;
	nfr->fn = f;
	nfr->clos = clos;
	nfr->ret_ip = NULL;
	nfr->pc = 0;
	nfr->callpc = 0;
	nfr->base = base;
	nfr->udepth = co->nuntracks;
	nfr->dst = dst;
	nfr->boundary = 0;
	nfr->inout = 0;
	nfr->tscalar = 0;
	return nfr;
}

// Fast slow-push fallback (out-of-line so hot call handlers stay tiny).
static AK_NOINLINE ak_frame *push_slow_t(ak_co *co, ak_frame *caller, const ak_tins *call_ip, const ak_tins *ret_ip, const ak_func *f, ak_closure *clos, uint32_t arg_off, uint32_t nargs, uint16_t dst) {
	uint32_t callpc = fast_ip_pc(caller, call_ip);
	caller->pc = fast_ip_pc(caller, ret_ip);
	caller->ret_ip = ret_ip;
	if (!ak_vm_push(co, f, clos, co->regs + arg_off, nargs, dst, false, callpc)) return NULL;
	return &co->frames[co->nframes - 1];
}

// Out-of-line 1-ref-arg push for IDX_CALLI_CLR non-scalar fallback.
static AK_NOINLINE ak_frame *push_one_ref_t(ak_co *co, ak_frame *caller, const ak_tins *call_ip, const ak_tins *ret_ip, const ak_func *g, void *obj, uint16_t tmp, uint16_t dst) {
	ak_val arg = {.p = obj};
	ak_frame *nfr = push_fast_t(co, caller, ret_ip, g, NULL, &arg, 1, dst);
	if (nfr) return nfr;
	ak_val *caller_R = co->regs + caller->base;
	caller_R[tmp].p = ak_retain(obj);
	nfr = push_slow_t(co, caller, call_ip, ret_ip, g, NULL, caller->base + tmp, 1, dst);
	if (!nfr) {
		ak_frame *cfr = &co->frames[co->nframes - 1];
		setref(co->regs + cfr->base, tmp, NULL);
		return NULL;
	}
	ak_val *cR = co->regs + co->frames[co->nframes - 2].base;
	setref(cR, tmp, NULL);
	return nfr;
}

// ---- Cold slow-path helpers (keeps every hot tail-call handler 100% stack-free!) ----

static AK_NOINLINE ak_fast_res fast_slow_overflow(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	ak_op_overflow();
	return fast_unwind(co, fr, ip, true);
}

static AK_NOINLINE ak_fast_res fast_slow_range_bc(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_op_range(R[ip->b].p, R[ip->c].i);
	return fast_unwind(co, fr, ip, true);
}

static AK_NOINLINE ak_fast_res fast_slow_range_bd(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_op_range(R[ip->b].p, R[ip->d].i);
	return fast_unwind(co, fr, ip, true);
}

static AK_NOINLINE ak_fast_res fast_slow_range_ab(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_op_range(R[ip->a].p, R[ip->b].i);
	return fast_unwind(co, fr, ip, true);
}

static AK_NOINLINE ak_fast_res fast_slow_range_ac(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_op_range(R[ip->a].p, R[ip->c].i);
	return fast_unwind(co, fr, ip, true);
}

static AK_NOINLINE ak_fast_res fast_slow_ret(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(ip);
	if (fr->fn->resume != NULL) return (ak_fast_res){.status = AK_RUN_PUSHED};
	const ak_tins *nip = fr->fn->tcode + fr->fn->pc_to_tins[fr->pc];
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		uint32_t pc = fast_ip_pc(fr, nip);
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = pc;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = nip, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_call_direct(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	const ak_func *g = (const ak_func *)ip->imm.p;
	uint32_t nargs = g->nparams;
	ak_frame *nfr = push_slow_t(co, fr, ip, ip + 1, g, NULL, fr->base + ip->b, nargs, ip->a);
	if (!nfr) return fast_unwind(co, &co->frames[co->nframes - 1], ip, false);
	if (AK_UNLIKELY(g->resume != NULL)) return (ak_fast_res){.status = AK_RUN_PUSHED};
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = 0;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = g->tcode, .R = co->regs + nfr->base, .fr = nfr};
}

static AK_NOINLINE ak_fast_res fast_slow_subis_call(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	int64_t v;
	if (AK_UNLIKELY(__builtin_sub_overflow(R[ip->b].i, (int64_t)(int16_t)ip->c, &v))) {
		ak_op_overflow();
		return fast_unwind(co, fr, ip, true);
	}
	R[ip->d].i = v;
	const ak_func *g = (const ak_func *)ip->imm.p;
	ak_frame *nfr = push_slow_t(co, fr, ip, ip + 1, g, NULL, fr->base + ip->d, 1, ip->a);
	if (!nfr) return fast_unwind(co, &co->frames[co->nframes - 1], ip, false);
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = 0;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = g->tcode, .R = co->regs + nfr->base, .fr = nfr};
}

static AK_NOINLINE ak_fast_res fast_slow_getf_jnone_call1(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	if (ip->d != 0xFFFF && R[ip->d].p != NULL) setref(R, ip->d, NULL);
	const ak_struct *obj = R[0].p;
	void *child = obj->f[ip->b].p;
	if (!child) return (ak_fast_res){.status = -1, .ip = ip->imm.t, .R = R, .fr = fr};
	const ak_func *g = &fr->fn->mod->funcs[ip->c];
	uint32_t callpc = fast_ip_pc(fr, ip);
	fr->pc = fast_ip_pc(fr, ip + 1);
	fr->ret_ip = ip + 1;
	ak_val arg = {.p = child};
	if (!ak_vm_push(co, g, NULL, &arg, 1, ip->a, false, callpc)) {
		return fast_unwind(co, &co->frames[co->nframes - 1], ip, false);
	}
	ak_frame *nfr = &co->frames[co->nframes - 1];
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = 0;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = g->tcode, .R = co->regs + nfr->base, .fr = nfr};
}

static AK_NOINLINE ak_fast_res fast_slow_idx_calli(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) {
		ak_op_range(arr, idx);
		return fast_unwind(co, fr, ip, true);
	}
	void *obj = AK_VALS(arr)[idx].p;
	if (AK_UNLIKELY(R[ip->d].p != NULL)) setref(R, ip->d, NULL);
	const ak_func *g = ic_lookup((ak_ic *)ip->imm.p, obj);
	if (AK_LIKELY(g->leaf_kind != AK_LEAF_NONE)) {
		if (AK_LIKELY(ip->a != 0xFFFF)) R[ip->a] = fast_eval_leaf(g, obj);
		return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
	}
	if (AK_UNLIKELY(g->native != NULL)) {
		R[ip->d].p = ak_retain(obj);
		fr->ret_ip = ip + 1;
		ak_val v = (g->flags & AK_F_MUT) ? call_native_mut(co, g, (uint32_t)(fr->base + ip->d), 1) : g->native(R + ip->d, NULL);
		fr = &co->frames[co->nframes - 1];
		R = co->regs + fr->base;
		setref(R, ip->d, NULL);
		if (AK_UNLIKELY(*co->err != NULL)) return fast_unwind(co, fr, ip, false);
		if (ip->a == 0xFFFF) ak_release_val(v, (ak_kind)g->ret);
		else store(fr->fn, R, ip->a, v);
		return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
	}
	ak_frame *nfr = push_one_ref_t(co, fr, ip, ip + 1, g, obj, ip->d, ip->a);
	if (AK_UNLIKELY(!nfr)) {
		fr = &co->frames[co->nframes - 1];
		return fast_unwind(co, fr, ip, false);
	}
	if (AK_UNLIKELY(g->resume != NULL)) return (ak_fast_res){.status = AK_RUN_PUSHED};
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = 0;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = g->tcode, .R = co->regs + nfr->base, .fr = nfr};
}

static AK_NOINLINE ak_fast_res fast_slow_setidx_bool_loop(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	int64_t idx = R[ip->b].i;
	int64_t step = R[ip->d].i;
	int64_t lim = R[ip->imm.u.k].i;
	for (;;) {
		if (AK_UNLIKELY(!ak_op_setidx(R, ip->a, idx, R[ip->c]))) return fast_unwind(co, fr, ip, true);
		if (AK_UNLIKELY(__builtin_add_overflow(idx, step, &idx))) {
			ak_op_overflow();
			return fast_unwind(co, fr, ip, true);
		}
		R[ip->b].i = idx;
		if (idx > lim) break;
#if AK_VM_DEBUGGER
		if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
			uint32_t pc = fast_ip_pc(fr, ip);
			fast_sync_frames(co);
			co->frames[co->nframes - 1].pc = pc;
			co->frames[co->nframes - 1].ret_ip = NULL;
			return (ak_fast_res){.status = AK_RUN_PUSHED};
		}
#endif
	}
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_add(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	double v = ro->f[ip->c].f + R[ip->d].f;
	R[ip->imm.u.k].f = v;
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->c, (ak_val){.f = v}))) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_sub(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	double v = ro->f[ip->c].f - R[ip->d].f;
	R[ip->imm.u.k].f = v;
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->c, (ak_val){.f = v}))) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_madd(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	double p = R[ip->d].f * R[ip->imm.u16[0]].f;
	R[ip->imm.u16[1]].f = p;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	double v = ro->f[ip->c].f + p;
	R[ip->imm.u16[2]].f = v;
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->c, (ak_val){.f = v}))) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_msub(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	double p = R[ip->d].f * R[ip->imm.u16[0]].f;
	R[ip->imm.u16[1]].f = p;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	double v = ro->f[ip->c].f - p;
	R[ip->imm.u16[2]].f = v;
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->c, (ak_val){.f = v}))) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_madd3(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	double m = R[ip->d].f, y0 = R[ip->imm.u16[3]].f;
	double d0 = R[ip->imm.u16[0]].f * y0, d1 = R[ip->imm.u16[1]].f * m, d2 = R[ip->imm.u16[2]].f * m;
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	uint16_t f0 = ip->c;
	if (!ak_op_setif(R, ip->a, idx, f0,     (ak_val){.f = ro->f[f0].f + d0})) return fast_unwind(co, fr, ip, true);
	ro = AK_VALS((ak_arr *)R[ip->a].p)[idx].p;
	if (!ak_op_setif(R, ip->a, idx, f0 + 1, (ak_val){.f = ro->f[f0 + 1].f + d1})) return fast_unwind(co, fr, ip, true);
	ro = AK_VALS((ak_arr *)R[ip->a].p)[idx].p;
	if (!ak_op_setif(R, ip->a, idx, f0 + 2, (ak_val){.f = ro->f[f0 + 2].f + d2})) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_msub3(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	double m = R[ip->d].f, y0 = R[ip->imm.u16[3]].f;
	double d0 = R[ip->imm.u16[0]].f * y0, d1 = R[ip->imm.u16[1]].f * m, d2 = R[ip->imm.u16[2]].f * m;
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	uint16_t f0 = ip->c;
	if (!ak_op_setif(R, ip->a, idx, f0,     (ak_val){.f = ro->f[f0].f - d0})) return fast_unwind(co, fr, ip, true);
	ro = AK_VALS((ak_arr *)R[ip->a].p)[idx].p;
	if (!ak_op_setif(R, ip->a, idx, f0 + 1, (ak_val){.f = ro->f[f0 + 1].f - d1})) return fast_unwind(co, fr, ip, true);
	ro = AK_VALS((ak_arr *)R[ip->a].p)[idx].p;
	if (!ak_op_setif(R, ip->a, idx, f0 + 2, (ak_val){.f = ro->f[f0 + 2].f - d2})) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_fma(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	const ak_struct *ro = AK_VALS(arr)[idx].p;
	double s = ro->f[ip->imm.u16[0]].f;
	double p = R[ip->c].f * s;
	double v = ro->f[ip->d].f + p;
	R[ip->imm.u16[1]].f = s;
	R[ip->imm.u16[2]].f = p;
	R[ip->imm.u16[3]].f = v;
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->d, (ak_val){.f = v}))) return fast_unwind(co, fr, ip, true);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_setif_fma3(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) { ak_op_range(arr, idx); return fast_unwind(co, fr, ip, true); }
	double sc = R[ip->c].f;
	uint16_t fs = ip->imm.u16[0], fd = ip->d;
	double s2 = 0, p2 = 0, v2 = 0;
	for (uint16_t k = 0; k < 3; k++) {
		const ak_struct *ro = AK_VALS((ak_arr *)R[ip->a].p)[idx].p;
		s2 = ro->f[fs + k].f;
		p2 = sc * s2;
		v2 = ro->f[fd + k].f + p2;
		if (!ak_op_setif(R, ip->a, idx, fd + k, (ak_val){.f = v2})) return fast_unwind(co, fr, ip, true);
	}
	R[ip->imm.u16[1]].f = s2;
	R[ip->imm.u16[2]].f = p2;
	R[ip->imm.u16[3]].f = v2;
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_arrpush_scalar(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(co);
	if (AK_UNLIKELY(R[ip->c].p != NULL)) setref(R, ip->c, NULL);
	ak_arr *arr = R[ip->a].p;
	ak_change_range(arr->len, -1, true);
	ak_arr_push_slow((ak_arr **)&R[ip->a].p, R[ip->b]);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_arrpush_ref(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(co);
	if (AK_UNLIKELY(R[ip->c].p != NULL)) setref(R, ip->c, NULL);
	ak_arr *arr = R[ip->a].p;
	ak_change_range(arr->len, -1, true);
	ak_val v = R[ip->b];
	if (ip->d) R[ip->b].p = NULL;
	else ak_retain(v.p);
	ak_arr_push_slow((ak_arr **)&R[ip->a].p, v);
	return (ak_fast_res){.status = -1, .ip = ip + 1, .R = R, .fr = fr};
}

// Cold return-with-closure helpers for scalar/fused returns when a 0-capture function
// is invoked through a closure (fr->clos != NULL).
static AK_NOINLINE ak_fast_res fast_finish_ret_clos(ak_co *co, ak_frame *fr, ak_val v, bool ref) {
	ak_closure *clos = fr->clos;
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (clos) ak_release(clos);
	if (AK_UNLIKELY(boundary || nf == 0)) {
		*co->out = v;
		return (ak_fast_res){.status = AK_RUN_RET};
	}
	fr = &co->frames[nf - 1];
	ak_val *cR = co->regs + fr->base;
	if (dst == 0xFFFF) {
		if (ref) ak_release(v.p);
	} else if (ref) {
		setref(cR, dst, v.p);
	} else {
		cR[dst] = v;
	}
	if (fr->fn->resume != NULL) return (ak_fast_res){.status = AK_RUN_PUSHED};
	const ak_tins *nip = fr->ret_ip ? fr->ret_ip : fr->fn->tcode + fr->fn->pc_to_tins[fr->pc];
#if AK_VM_DEBUGGER
	if (AK_UNLIKELY(atomic_load_explicit(&ak_dbg_on, memory_order_relaxed))) {
		uint32_t pc = fast_ip_pc(fr, nip);
		fast_sync_frames(co);
		co->frames[co->nframes - 1].pc = pc;
		co->frames[co->nframes - 1].ret_ip = NULL;
		return (ak_fast_res){.status = AK_RUN_PUSHED};
	}
#endif
	return (ak_fast_res){.status = -1, .ip = nip, .R = cR, .fr = fr};
}

static AK_NOINLINE ak_fast_res fast_slow_ret_clos_scalar(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	return fast_finish_ret_clos(co, fr, R[ip->a], false);
}

static AK_NOINLINE ak_fast_res fast_slow_ret_clos_addi(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->b].i, R[ip->c].i, &v))) {
		ak_op_overflow();
		return fast_unwind(co, fr, ip, true);
	}
	return fast_finish_ret_clos(co, fr, (ak_val){.i = v}, false);
}

static AK_NOINLINE ak_fast_res fast_slow_ret_clos_jneis(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	ak_val v = {.p = ak_retain(fr->fn->mod->globals[ip->c].p)};
	return fast_finish_ret_clos(co, fr, v, true);
}

// Switchpoint check for debugger/profiler (only checked on backward jumps, CALL, RET).
#if AK_VM_DEBUGGER
#define T_DBG_ON() atomic_load_explicit(&ak_dbg_on, memory_order_relaxed)
#else
#define T_DBG_ON() (0)
#endif

// ---- Dispatch macros: identical handler bodies for musttail and switch modes ----

#if AK_VM_TAILCALL

#define T_DECL(name) static int AK_VM_CC th_##name(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr);
AK_TOP_LIST(T_DECL)
#undef T_DECL

const ak_tins_fn ak_vm_handlers[AK_TOP__COUNT] = {
#define T_ENTRY(name) th_##name,
	AK_TOP_LIST(T_ENTRY)
#undef T_ENTRY
};

#if AK_VM_DEBUGGER
static AK_NOINLINE int AK_VM_CC th_do_switch(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	uint32_t pc = fast_ip_pc(fr, ip);
	fast_sync_frames(co);
	co->frames[co->nframes - 1].pc = pc;
	co->frames[co->nframes - 1].ret_ip = NULL;
	return AK_RUN_PUSHED;
}
#define T_SWITCH(next_ip) do { \
		if (AK_UNLIKELY(T_DBG_ON())) { __attribute__((musttail)) return th_do_switch((next_ip), R, co, fr); } \
	} while (0)
#else
#define T_SWITCH(next_ip) ((void)0)
#endif

static AK_NOINLINE int AK_VM_CC th_do_thrown(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	ak_fast_res r = fast_unwind(co, fr, ip, true);
	if (r.status >= 0) return r.status;
	__attribute__((musttail)) return r.ip->fn(r.ip, r.R, co, r.fr);
}

static AK_NOINLINE int AK_VM_CC th_do_unwind(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	ak_fast_res r = fast_unwind(co, fr, ip, false);
	if (r.status >= 0) return r.status;
	__attribute__((musttail)) return r.ip->fn(r.ip, r.R, co, r.fr);
}

static AK_NOINLINE int AK_VM_CC th_do_rethrow(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
	AK_UNUSED(R);
	ak_fast_res r = fast_rethrow(co, fr, ip);
	if (r.status >= 0) return r.status;
	__attribute__((musttail)) return r.ip->fn(r.ip, r.R, co, r.fr);
}

#define T_DEF_SLOW(name) \
	static AK_NOINLINE int AK_VM_CC th_slow_##name(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) { \
		ak_fast_res r = fast_slow_##name(ip, R, co, fr); \
		if (r.status >= 0) return r.status; \
		__attribute__((musttail)) return r.ip->fn(r.ip, r.R, co, r.fr); \
	}

T_DEF_SLOW(overflow)
T_DEF_SLOW(range_bc)
T_DEF_SLOW(range_bd)
T_DEF_SLOW(range_ab)
T_DEF_SLOW(range_ac)
T_DEF_SLOW(ret)
T_DEF_SLOW(call_direct)
T_DEF_SLOW(subis_call)
T_DEF_SLOW(getf_jnone_call1)
T_DEF_SLOW(idx_calli)
T_DEF_SLOW(setidx_bool_loop)
T_DEF_SLOW(setif_add)
T_DEF_SLOW(setif_sub)
T_DEF_SLOW(setif_madd)
T_DEF_SLOW(setif_msub)
T_DEF_SLOW(setif_madd3)
T_DEF_SLOW(setif_msub3)
T_DEF_SLOW(setif_fma)
T_DEF_SLOW(setif_fma3)
T_DEF_SLOW(arrpush_scalar)
T_DEF_SLOW(arrpush_ref)
T_DEF_SLOW(ret_clos_scalar)
T_DEF_SLOW(ret_clos_addi)
T_DEF_SLOW(ret_clos_jneis)
#undef T_DEF_SLOW

#define T_OP(name) static int AK_VM_CC th_##name(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
#define T_END }
#define T_NEXT_AT(nip) do { const ak_tins *n_ = (nip); __attribute__((musttail)) return n_->fn(n_, R, co, fr); } while (0)
#define T_NEXT() T_NEXT_AT(ip + 1)
#define T_JUMP(tgt) do { const ak_tins *t_ = (tgt); __attribute__((musttail)) return t_->fn(t_, R, co, fr); } while (0)
#define T_JUMP_CHK(tgt, back) do { \
		const ak_tins *t_ = (tgt); \
		if (back) T_SWITCH(t_); \
		__attribute__((musttail)) return t_->fn(t_, R, co, fr); \
	} while (0)
#define T_THROWN() do { __attribute__((musttail)) return th_do_thrown(ip, R, co, fr); } while (0)
#define T_UNWIND() do { __attribute__((musttail)) return th_do_unwind(ip, R, co, fr); } while (0)
#define T_RETHROW_GO() do { __attribute__((musttail)) return th_do_rethrow(ip, R, co, fr); } while (0)
#define T_SLOW(name) do { __attribute__((musttail)) return th_slow_##name(ip, R, co, fr); } while (0)

#else

#if AK_VM_DEBUGGER
#define T_SWITCH(next_ip) do { \
		if (AK_UNLIKELY(T_DBG_ON())) { \
			uint32_t pc_ = fast_ip_pc(fr, (next_ip)); \
			fast_sync_frames(co); \
			co->frames[co->nframes - 1].pc = pc_; \
			co->frames[co->nframes - 1].ret_ip = NULL; \
			return AK_RUN_PUSHED; \
		} \
	} while (0)
#else
#define T_SWITCH(next_ip) ((void)0)
#endif

static int interp_fast_switch(const ak_tins *ip, ak_val *R, ak_co *co, ak_frame *fr) {
dispatch_loop:
	switch (ip->op) {

#define T_OP(name) case AK_TOP_##name: {
#define T_END }
#define T_NEXT_AT(nip) do { ip = (nip); goto dispatch_loop; } while (0)
#define T_NEXT() do { ip++; goto dispatch_loop; } while (0)
#define T_JUMP(tgt) do { ip = (tgt); goto dispatch_loop; } while (0)
#define T_JUMP_CHK(tgt, back) do { \
		ip = (tgt); \
		if (back) T_SWITCH(ip); \
		goto dispatch_loop; \
	} while (0)
#define T_THROWN() do { \
		ak_fast_res r_ = fast_unwind(co, fr, ip, true); \
		if (r_.status >= 0) return r_.status; \
		ip = r_.ip; R = r_.R; fr = r_.fr; \
		goto dispatch_loop; \
	} while (0)
#define T_UNWIND() do { \
		ak_fast_res r_ = fast_unwind(co, fr, ip, false); \
		if (r_.status >= 0) return r_.status; \
		ip = r_.ip; R = r_.R; fr = r_.fr; \
		goto dispatch_loop; \
	} while (0)
#define T_RETHROW_GO() do { \
		ak_fast_res r_ = fast_rethrow(co, fr, ip); \
		if (r_.status >= 0) return r_.status; \
		ip = r_.ip; R = r_.R; fr = r_.fr; \
		goto dispatch_loop; \
	} while (0)
#define T_SLOW(name) do { \
		ak_fast_res r_ = fast_slow_##name(ip, R, co, fr); \
		if (r_.status >= 0) return r_.status; \
		ip = r_.ip; R = r_.R; fr = r_.fr; \
		goto dispatch_loop; \
	} while (0)

#endif

#define T_OVERFLOW() T_SLOW(overflow)
#define T_RANGE_BC() T_SLOW(range_bc)
#define T_RANGE_BD() T_SLOW(range_bd)
#define T_RANGE_AB() T_SLOW(range_ab)
#define T_RANGE_AC() T_SLOW(range_ac)
#define T_RET_RESUME() do { \
		const ak_tins *nip_ = fr->ret_ip; \
		if (AK_LIKELY(nip_ != NULL)) { \
			T_SWITCH(nip_); \
			T_NEXT_AT(nip_); \
		} \
		T_SLOW(ret); \
	} while (0)

#define T_SAVE() (fr->ret_ip = ip + 1)
#define T_RELOAD() do { fr = &co->frames[co->nframes - 1]; R = co->regs + fr->base; } while (0)
#define T_CHECK_ERR() do { if (AK_UNLIKELY(*co->err != NULL)) T_UNWIND(); } while (0)

// ---- Handler definitions ----

T_OP(NOP)
	T_NEXT();
T_END

T_OP(MOV)
	R[ip->a] = R[ip->b];
	T_NEXT();
T_END

T_OP(MOVR)
	if (ip->a != ip->b) setref(R, ip->a, ak_retain(R[ip->b].p));
	T_NEXT();
T_END

T_OP(MOVR_MOVE)
	void *p = R[ip->b].p;
	R[ip->b].p = NULL;
	setref(R, ip->a, p);
	T_NEXT();
T_END

T_OP(CLR)
	setref(R, ip->a, NULL);
	T_NEXT();
T_END

T_OP(KINT)
	R[ip->a].i = ip->imm.i;
	T_NEXT();
T_END

T_OP(KSMALL)
	R[ip->a].i = ip->imm.i;
	T_NEXT();
T_END

T_OP(KFLOAT)
	R[ip->a].f = ip->imm.f;
	T_NEXT();
T_END

T_OP(KSTR)
	setref(R, ip->a, (void *)ip->imm.p);
	T_NEXT();
T_END

T_OP(KNONE)
	setref(R, ip->a, NULL);
	T_NEXT();
T_END

T_OP(GGET_SCALAR)
	R[ip->a] = fr->fn->mod->globals[ip->imm.u32];
	T_NEXT();
T_END

T_OP(GGET_REF)
	setref(R, ip->a, ak_retain(fr->fn->mod->globals[ip->imm.u32].p));
	T_NEXT();
T_END

T_OP(GSET_SCALAR)
	fr->fn->mod->globals[ip->imm.u32] = R[ip->a];
	T_NEXT();
T_END

T_OP(GSET_REF)
	ak_val *g = &fr->fn->mod->globals[ip->imm.u32];
	void *old = g->p;
	g->p = ak_retain(R[ip->a].p);
	ak_release(old);
	T_NEXT();
T_END

T_OP(GTAKE)
	ak_val *g = &fr->fn->mod->globals[ip->imm.u32];
	setref(R, ip->a, g->p);
	g->p = NULL;
	T_NEXT();
T_END

// ---- Ints ----

T_OP(ADDI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->b].i, R[ip->c].i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(SUBI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_sub_overflow(R[ip->b].i, R[ip->c].i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(MULI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_mul_overflow(R[ip->b].i, R[ip->c].i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(DIVI)
	if (AK_UNLIKELY(!ak_op_divi(R, ip->a, ip->b, ip->c, false))) T_THROWN();
	T_NEXT();
T_END

T_OP(MODI)
	if (AK_UNLIKELY(!ak_op_divi(R, ip->a, ip->b, ip->c, true))) T_THROWN();
	T_NEXT();
T_END

T_OP(NEGI)
	if (AK_UNLIKELY(!ak_op_negi(R, ip->a, ip->b))) T_THROWN();
	T_NEXT();
T_END

T_OP(WADDI) R[ip->a].i = (int64_t)((uint64_t)R[ip->b].i + (uint64_t)R[ip->c].i); T_NEXT(); T_END
T_OP(WSUBI) R[ip->a].i = (int64_t)((uint64_t)R[ip->b].i - (uint64_t)R[ip->c].i); T_NEXT(); T_END
T_OP(WMULI) R[ip->a].i = (int64_t)((uint64_t)R[ip->b].i * (uint64_t)R[ip->c].i); T_NEXT(); T_END
T_OP(ADDIK) R[ip->a].i = (int64_t)((uint64_t)R[ip->b].i + (uint64_t)ip->imm.i); T_NEXT(); T_END
T_OP(EQI) R[ip->a].i = R[ip->b].i == R[ip->c].i; T_NEXT(); T_END
T_OP(NEI) R[ip->a].i = R[ip->b].i != R[ip->c].i; T_NEXT(); T_END
T_OP(LTI) R[ip->a].i = R[ip->b].i < R[ip->c].i; T_NEXT(); T_END
T_OP(LEI) R[ip->a].i = R[ip->b].i <= R[ip->c].i; T_NEXT(); T_END
T_OP(BAND) R[ip->a].i = R[ip->b].i & R[ip->c].i; T_NEXT(); T_END
T_OP(BOR) R[ip->a].i = R[ip->b].i | R[ip->c].i; T_NEXT(); T_END
T_OP(BXOR) R[ip->a].i = R[ip->b].i ^ R[ip->c].i; T_NEXT(); T_END
T_OP(BNOT) R[ip->a].i = ~R[ip->b].i; T_NEXT(); T_END
T_OP(SHL) if (AK_UNLIKELY(!ak_op_shift(R, ip->a, ip->b, ip->c, false))) T_THROWN(); T_NEXT(); T_END
T_OP(SHR) if (AK_UNLIKELY(!ak_op_shift(R, ip->a, ip->b, ip->c, true))) T_THROWN(); T_NEXT(); T_END
T_OP(POWI) if (AK_UNLIKELY(!ak_op_pown(R, ip->a, ip->b, ip->c, AK_I64 | (AK_I64 << 4)))) T_THROWN(); T_NEXT(); T_END

T_OP(ADDN) if (AK_UNLIKELY(!ak_op_addn(R, ip->a, ip->b, ip->c, ip->d))) T_THROWN(); T_NEXT(); T_END
T_OP(SUBN) if (AK_UNLIKELY(!ak_op_subn(R, ip->a, ip->b, ip->c, ip->d))) T_THROWN(); T_NEXT(); T_END
T_OP(MULN) if (AK_UNLIKELY(!fast_muln(R, ip->a, ip->b, ip->c, ip->d))) T_THROWN(); T_NEXT(); T_END
T_OP(DIVN) if (AK_UNLIKELY(!ak_op_divn(R, ip->a, ip->b, ip->c, ip->d, false))) T_THROWN(); T_NEXT(); T_END
T_OP(MODN) if (AK_UNLIKELY(!ak_op_divn(R, ip->a, ip->b, ip->c, ip->d, true))) T_THROWN(); T_NEXT(); T_END
T_OP(NEGN) if (AK_UNLIKELY(!ak_op_negn(R, ip->a, ip->b, ip->c))) T_THROWN(); T_NEXT(); T_END
T_OP(POWN) if (AK_UNLIKELY(!ak_op_pown(R, ip->a, ip->b, ip->c, ip->d))) T_THROWN(); T_NEXT(); T_END
T_OP(SHLN) if (AK_UNLIKELY(!fast_shiftn(R, ip->a, ip->b, ip->c, ip->d, false))) T_THROWN(); T_NEXT(); T_END
T_OP(SHRN) if (AK_UNLIKELY(!fast_shiftn(R, ip->a, ip->b, ip->c, ip->d, true))) T_THROWN(); T_NEXT(); T_END
T_OP(LTU) R[ip->a].i = (uint64_t)R[ip->b].i < (uint64_t)R[ip->c].i; T_NEXT(); T_END
T_OP(LEU) R[ip->a].i = (uint64_t)R[ip->b].i <= (uint64_t)R[ip->c].i; T_NEXT(); T_END
T_OP(WRAP) R[ip->a].i = ak_int_wrap(R[ip->b].i, ip->c); T_NEXT(); T_END
T_OP(CONVN) if (AK_UNLIKELY(!ak_op_convn(R, ip->a, ip->b, ip->c))) T_THROWN(); T_NEXT(); T_END
T_OP(CLAMPN) R[ip->a].i = ak_int_clamp(R[ip->b].i, ip->c >> 4, ip->c & 15); T_NEXT(); T_END
T_OP(F2N) R[ip->a].i = ak_op_f2n(R[ip->b].f, ip->c); T_NEXT(); T_END
T_OP(U2F) R[ip->a].f = (double)(uint64_t)R[ip->b].i; T_NEXT(); T_END

// ---- Floats ----

T_OP(ADDF) R[ip->a].f = R[ip->b].f + R[ip->c].f; T_NEXT(); T_END
T_OP(SUBF) R[ip->a].f = R[ip->b].f - R[ip->c].f; T_NEXT(); T_END
T_OP(MULF) R[ip->a].f = R[ip->b].f * R[ip->c].f; T_NEXT(); T_END
T_OP(DIVF) R[ip->a].f = R[ip->b].f / R[ip->c].f; T_NEXT(); T_END
T_OP(MODF) R[ip->a].f = fmod(R[ip->b].f, R[ip->c].f); T_NEXT(); T_END
T_OP(POWF) R[ip->a].f = pow(R[ip->b].f, R[ip->c].f); T_NEXT(); T_END
T_OP(NEGF) R[ip->a].f = -R[ip->b].f; T_NEXT(); T_END
T_OP(EQF) R[ip->a].i = R[ip->b].f == R[ip->c].f; T_NEXT(); T_END
T_OP(NEF) R[ip->a].i = R[ip->b].f != R[ip->c].f; T_NEXT(); T_END
T_OP(LTF) R[ip->a].i = R[ip->b].f < R[ip->c].f; T_NEXT(); T_END
T_OP(LEF) R[ip->a].i = R[ip->b].f <= R[ip->c].f; T_NEXT(); T_END
T_OP(I2F) R[ip->a].f = (double)R[ip->b].i; T_NEXT(); T_END
T_OP(F2I) R[ip->a].i = ak_op_f2i(R[ip->b].f); T_NEXT(); T_END
T_OP(NOT) R[ip->a].i = !R[ip->b].i; T_NEXT(); T_END

// ---- Equality & strings ----

T_OP(EQ_SCALAR) R[ip->a].i = R[ip->b].i == R[ip->c].i; T_NEXT(); T_END
T_OP(EQ_FLOAT) R[ip->a].i = R[ip->b].f == R[ip->c].f; T_NEXT(); T_END
T_OP(EQ_REF)
	T_SAVE();
	bool eq = ak_val_eq(R[ip->b], R[ip->c], AK_K_REF);
	T_RELOAD();
	R[ip->a].i = eq;
	T_NEXT();
T_END

T_OP(NE_SCALAR) R[ip->a].i = R[ip->b].i != R[ip->c].i; T_NEXT(); T_END
T_OP(NE_FLOAT) R[ip->a].i = R[ip->b].f != R[ip->c].f; T_NEXT(); T_END
T_OP(NE_REF)
	T_SAVE();
	bool eq = ak_val_eq(R[ip->b], R[ip->c], AK_K_REF);
	T_RELOAD();
	R[ip->a].i = !eq;
	T_NEXT();
T_END

T_OP(ISNONE) R[ip->a].i = R[ip->b].p == NULL; T_NEXT(); T_END
T_OP(CONCAT) ak_op_concat(R, ip->a, ip->b, ip->c); T_NEXT(); T_END
T_OP(TOSTR) setref(R, ip->a, ak_op_tostr(R[ip->b], ip->c)); T_NEXT(); T_END
T_OP(INTERP) setref(R, ip->a, ak_op_interp(R, ip->b, ip->c, (const ak_str *)ip->imm.p)); T_NEXT(); T_END
T_OP(LTS) R[ip->a].i = ak_str_cmp(R[ip->b].p, R[ip->c].p) < 0; T_NEXT(); T_END

// ---- Control ----

T_OP(JMP) T_JUMP(ip->imm.t); T_END
T_OP(JMP_BACK) T_JUMP_CHK(ip->imm.t, 1); T_END
T_OP(JT) if (R[ip->a].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JF) if (!R[ip->a].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JNONE) if (!R[ip->a].p) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JSOME) if (R[ip->a].p) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(ISSHAPE) R[ip->a].i = ak_op_isshape(R[ip->b].p, (const ak_shape *)ip->imm.p); T_NEXT(); T_END

// ---- Calls & returns ----

// Specialized 1-arg call to a scalar-only bytecode function (no refs, no mut, no clos).
T_OP(CALL_SCALAR1)
	const ak_func *g = (const ak_func *)ip->imm.p;
	if (AK_UNLIKELY(g->leaf_kind != AK_LEAF_NONE)) {
		R[ip->a] = fast_eval_leaf(g, R[ip->b].p);
		T_NEXT();
	}
	uint32_t base = co->top, nf = co->nframes;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		nR[0] = R[ip->b];
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = 0;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(call_direct);
T_END

T_OP(CALL_SCALAR)
	const ak_func *g = (const ak_func *)ip->imm.p;
	uint32_t base = co->top, nf = co->nframes;
	uint32_t nargs = ip->c;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		for (uint32_t i = 0; i < nargs; i++) nR[i] = R[ip->b + i];
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = 0;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(call_direct);
T_END

// Specialized 1-non-ref-arg call to a bytecode function with owned refs (e.g. trees make!).
T_OP(CALL_INT1)
	const ak_func *g = (const ak_func *)ip->imm.p;
	uint32_t base = co->top, nf = co->nframes;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		const uint16_t *orefs = g->orefs;
		for (uint32_t j = 0, n = g->norefs; j < n; j++) nR[orefs[j]].p = NULL;
		nR[0] = R[ip->b];
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = 0;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(call_direct);
T_END

T_OP(CALL_FAST)
	const ak_func *g = (const ak_func *)ip->imm.p;
	ak_frame *nfr = push_fast_t(co, fr, ip + 1, g, NULL, R + ip->b, ip->c, ip->a);
	if (AK_UNLIKELY(!nfr)) {
		nfr = push_slow_t(co, fr, ip, ip + 1, g, NULL, fr->base + ip->b, ip->c, ip->a);
		if (!nfr) T_UNWIND();
	}
	fr = nfr;
	R = co->regs + fr->base;
	if (AK_UNLIKELY(g->resume != NULL)) return AK_RUN_PUSHED;
	T_SWITCH(g->tcode);
	T_NEXT_AT(g->tcode);
T_END

T_OP(CALL_NATIVE)
	const ak_func *g = (const ak_func *)ip->imm.p;
	T_SAVE();
	ak_val v = (g->flags & AK_F_MUT) ? call_native_mut(co, g, (uint32_t)(fr->base + ip->b), ip->c) : g->native(R + ip->b, NULL);
	T_RELOAD();
	T_CHECK_ERR();
	if (ip->a == 0xFFFF) ak_release_val(v, (ak_kind)g->ret);
	else store(fr->fn, R, ip->a, v);
	T_NEXT();
T_END

T_OP(CALLC)
	ak_closure *c = R[ip->b].p;
	if (AK_UNLIKELY(!c)) ak_panic("vm: calling none");
	if (AK_LIKELY(ak_op_pushes(co, c) && ((fr->fn->flags & AK_F_ASYNC) || !(((const ak_func *)c->fn)->flags & AK_F_ASYNC)))) {
		const ak_func *g = (const ak_func *)c->fn;
		ak_frame *nfr = push_fast_t(co, fr, ip + 1, g, c, R + ip->c, ip->d, ip->a);
		if (AK_UNLIKELY(!nfr)) {
			nfr = push_slow_t(co, fr, ip, ip + 1, g, c, fr->base + ip->c, ip->d, ip->a);
			if (!nfr) T_UNWIND();
		}
		fr = nfr;
		R = co->regs + fr->base;
		if (AK_UNLIKELY(g->resume != NULL)) return AK_RUN_PUSHED;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SAVE();
	ak_val v = call_copied(co, NULL, c, (uint32_t)(fr->base + ip->c), ip->d);
	T_RELOAD();
	T_CHECK_ERR();
	store(fr->fn, R, ip->a, v);
	T_NEXT();
T_END

T_OP(CALLB_LEAF)
	ak_builtin_fn bf = (ak_builtin_fn)(uintptr_t)ip->imm.p;
	fr->ret_ip = ip + 1;
	ak_val v = call_leaf(co, bf, R + ip->b, ip->c);
	T_CHECK_ERR();
	store(fr->fn, R, ip->a, v);
	T_NEXT();
T_END

T_OP(CALLB_SLOW)
	ak_builtin_fn bf = (ak_builtin_fn)(uintptr_t)ip->imm.p;
	T_SAVE();
	ak_val v = call_copied(co, bf, NULL, (uint32_t)(fr->base + ip->b), ip->c);
	T_RELOAD();
	T_CHECK_ERR();
	store(fr->fn, R, ip->a, v);
	T_NEXT();
T_END

T_OP(CALLB_SQRT)
	R[ip->a].f = sqrt(R[ip->b].f);
	T_NEXT();
T_END

T_OP(CALLB_BYTES_LEN)
	const ak_str *s = R[ip->b].p;
	R[ip->a].i = s ? (int64_t)s->len : 0;
	T_NEXT();
T_END

T_OP(CALLI_IC)
	ak_ic *ic = (ak_ic *)ip->imm.p;
	void *obj = R[ip->b].p;
	const ak_func *g = ic_lookup(ic, obj);
	if (AK_LIKELY(g->leaf_kind != AK_LEAF_NONE && ip->c == 1)) {
		if (AK_LIKELY(ip->a != 0xFFFF)) R[ip->a] = fast_eval_leaf(g, obj);
		T_NEXT();
	}
	if (AK_UNLIKELY(g->native != NULL)) {
		T_SAVE();
		ak_val v = (g->flags & AK_F_MUT) ? call_native_mut(co, g, (uint32_t)(fr->base + ip->b), ip->c) : g->native(R + ip->b, NULL);
		T_RELOAD();
		T_CHECK_ERR();
		if (ip->a == 0xFFFF) ak_release_val(v, (ak_kind)g->ret);
		else store(fr->fn, R, ip->a, v);
		T_NEXT();
	}
	ak_frame *nfr = push_fast_t(co, fr, ip + 1, g, NULL, R + ip->b, ip->c, ip->a);
	if (AK_UNLIKELY(!nfr)) {
		nfr = push_slow_t(co, fr, ip, ip + 1, g, NULL, fr->base + ip->b, ip->c, ip->a);
		if (!nfr) T_UNWIND();
	}
	fr = nfr;
	R = co->regs + fr->base;
	if (AK_UNLIKELY(g->resume != NULL)) return AK_RUN_PUSHED;
	T_SWITCH(g->tcode);
	T_NEXT_AT(g->tcode);
T_END

// Fast scalar return (0 owned refs written, !mut, scalar result).
T_OP(RET_SCALAR)
	if (AK_UNLIKELY(fr->clos != NULL)) T_SLOW(ret_clos_scalar);
	ak_val v = R[ip->a];
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (AK_UNLIKELY(boundary || nf == 0)) {
		*co->out = v;
		return AK_RUN_RET;
	}
	fr--;
	R = co->regs + fr->base;
	if (AK_LIKELY(dst != 0xFFFF)) R[dst] = v;
	T_RET_RESUME();
T_END

T_OP(RET)
	const ak_func *F = fr->fn;
	ak_val v = R[ip->a];
	bool ref = F->kinds[ip->a] == AK_K_REF;
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	if (AK_LIKELY(!fr->inout)) {
		const uint16_t *orefs = F->orefs;
		uint32_t keep = ip->a;
		for (uint32_t j = 0, n = F->norefs; j < n; j++) {
			uint32_t r = orefs[j];
			if (r != keep) ak_release(R[r].p);
		}
		ak_closure *c = fr->clos;
		co->top = fr->base;
		co->nframes--;
		if (c) ak_release(c);
	} else {
		ak_vm_pop(co, ref ? (int)ip->a : -1);
	}
	if (AK_UNLIKELY(boundary || co->nframes == 0)) {
		*co->out = v;
		return AK_RUN_RET;
	}
	fr = &co->frames[co->nframes - 1];
	R = co->regs + fr->base;
	if (dst == 0xFFFF) {
		if (ref) ak_release(v.p);
	} else {
		store(fr->fn, R, dst, v);
	}
	if (AK_UNLIKELY(fr->fn->resume != NULL)) return AK_RUN_PUSHED;
	const ak_tins *nip = fr->ret_ip ? fr->ret_ip : fr->fn->tcode + fr->fn->pc_to_tins[fr->pc];
	T_SWITCH(nip);
	T_NEXT_AT(nip);
T_END

T_OP(RET0)
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	ak_vm_pop(co, -1);
	if (AK_UNLIKELY(boundary || co->nframes == 0)) {
		*co->out = (ak_val){0};
		return AK_RUN_RET;
	}
	fr = &co->frames[co->nframes - 1];
	R = co->regs + fr->base;
	if (dst != 0xFFFF) store(fr->fn, R, dst, (ak_val){0});
	if (AK_UNLIKELY(fr->fn->resume != NULL)) return AK_RUN_PUSHED;
	const ak_tins *nip = fr->ret_ip ? fr->ret_ip : fr->fn->tcode + fr->fn->pc_to_tins[fr->pc];
	T_SWITCH(nip);
	T_NEXT_AT(nip);
T_END

T_OP(THROW)
	void *e = R[ip->a].p;
	R[ip->a].p = NULL;
	uint32_t ipc = fast_ip_pc(fr, ip);
	fast_sync_frames(co);
	fr = &co->frames[co->nframes - 1];
	fr->pc = ipc + 1;
	fr->ret_ip = NULL;
	ak_throw(e);
	T_UNWIND();
T_END

T_OP(CATCH)
	setref(R, ip->a, ak_error_take());
	T_NEXT();
T_END

T_OP(RETHROW)
	void *e = R[ip->a].p;
	R[ip->a].p = NULL;
	ak_throw(e);
	T_RETHROW_GO();
T_END

// ---- Closures, boxes, structs, enums ----

T_OP(CLOS) setref(R, ip->a, ak_op_clos((const ak_func *)ip->imm.p, R + ip->b)); T_NEXT(); T_END
T_OP(CAP_SCALAR) R[ip->a] = fr->clos->caps[ip->b]; T_NEXT(); T_END
T_OP(CAP_REF) setref(R, ip->a, ak_retain(fr->clos->caps[ip->b].p)); T_NEXT(); T_END
T_OP(VBOX) ak_op_vbox(R, ip->a, R[ip->b], ip->c); T_NEXT(); T_END
T_OP(VGET_SCALAR) R[ip->a] = ((const ak_box *)R[ip->b].p)->v; T_NEXT(); T_END
T_OP(VGET_REF) setref(R, ip->a, ak_retain(((const ak_box *)R[ip->b].p)->v.p)); T_NEXT(); T_END
T_OP(VSET_SCALAR) ((ak_box *)R[ip->a].p)->v = R[ip->b]; T_NEXT(); T_END
T_OP(VSET_REF)
	ak_box *b = R[ip->a].p;
	void *old = b->v.p;
	b->v.p = ak_retain(R[ip->b].p);
	ak_release(old);
	T_NEXT();
T_END
T_OP(VTAKE) ak_op_vtake(R, ip->a, R[ip->b].p); T_NEXT(); T_END

T_OP(NEWS) setref(R, ip->a, ak_op_news((const ak_shape *)ip->imm.p, R + ip->b)); T_NEXT(); T_END

T_OP(NEWS_MOVE)
	const ak_shape *s = (const ak_shape *)ip->imm.p;
	ak_struct *o = ak_struct_new(s);
	ak_val *f = R + ip->b;
	uint16_t mask = ip->c;
	for (uint16_t i = 0; i < s->nfields; i++) {
		o->f[i] = f[i];
		if (s->kinds[i] == AK_K_REF) {
			if (mask & (1u << i)) f[i].p = NULL;
			else ak_retain(o->f[i].p);
		}
	}
	setref(R, ip->a, o);
	T_NEXT();
T_END

T_OP(GETF_SCALAR) R[ip->a] = ((const ak_struct *)R[ip->b].p)->f[ip->c]; T_NEXT(); T_END
T_OP(GETF_REF) setref(R, ip->a, ak_retain(((const ak_struct *)R[ip->b].p)->f[ip->c].p)); T_NEXT(); T_END

T_OP(SETF_SCALAR)
	ak_struct *o = R[ip->a].p;
	if (AK_UNLIKELY(!ak_unique(o))) o = ak_struct_mut((ak_struct **)&R[ip->a].p);
	o->f[ip->b] = R[ip->c];
	T_NEXT();
T_END

T_OP(SETF_REF)
	ak_struct *o = ak_struct_mut((ak_struct **)&R[ip->a].p);
	void *old = o->f[ip->b].p;
	o->f[ip->b].p = ak_retain(R[ip->c].p);
	ak_release(old);
	T_NEXT();
T_END

T_OP(NEWE) setref(R, ip->a, ak_op_newe((const ak_shape *)ip->imm.p, ip->b, R + ip->c)); T_NEXT(); T_END
T_OP(ECASE) R[ip->a].i = ak_enum_case(R[ip->b].p); T_NEXT(); T_END
T_OP(GETP_SCALAR) R[ip->a] = ((const ak_enum *)R[ip->b].p)->f[ip->c]; T_NEXT(); T_END
T_OP(GETP_REF) setref(R, ip->a, ak_retain(((const ak_enum *)R[ip->b].p)->f[ip->c].p)); T_NEXT(); T_END
T_OP(BOX) setref(R, ip->a, ak_box_new((ak_kind)ip->c, R[ip->b])); T_NEXT(); T_END
T_OP(UNBOX) R[ip->a] = ((const ak_box *)R[ip->b].p)->v; T_NEXT(); T_END

// ---- Arrays ----

T_OP(NEWA) setref(R, ip->a, ak_op_newa((ak_kind)ip->b, (const ak_shape *)ip->imm.p, R + ip->c, ip->d)); T_NEXT(); T_END

T_OP(IDX_SCALAR)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	if (AK_LIKELY(arr->elem == AK_E_VAL)) R[ip->a] = AK_VALS(arr)[idx];
	else ak_op_idx_packed(R, ip->a, arr, idx);
	T_NEXT();
T_END

T_OP(IDX_REF)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	setref(R, ip->a, ak_retain(AK_VALS(arr)[idx].p));
	T_NEXT();
T_END

T_OP(IDX_BOOL)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	if (AK_LIKELY(arr->elem == AK_E_BOOL)) R[ip->a].i = AK_BOOLS(arr)[idx];
	else R[ip->a] = AK_VALS(arr)[idx];
	T_NEXT();
T_END

T_OP(SETIDX_SCALAR)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_AB();
	if (AK_LIKELY(ak_unique(arr) && arr->elem == AK_E_VAL)) {
		AK_VALS(arr)[idx] = R[ip->c];
	} else {
		if (AK_UNLIKELY(!ak_op_setidx(R, ip->a, idx, R[ip->c]))) T_THROWN();
	}
	T_NEXT();
T_END

T_OP(SETIDX_REF)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_AB();
	ak_val v = R[ip->c];
	if (AK_LIKELY(ak_unique(arr))) {
		ak_retain(v.p);
		void *old = AK_VALS(arr)[idx].p;
		AK_VALS(arr)[idx] = v;
		ak_release(old);
	} else {
		ak_retain(v.p);
		ak_arr_set((ak_arr **)&R[ip->a].p, idx, v);
	}
	T_NEXT();
T_END

T_OP(SETIDX_BOOL)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_AB();
	if (AK_LIKELY(ak_unique(arr) && arr->elem == AK_E_BOOL)) {
		AK_BOOLS(arr)[idx] = R[ip->c].i != 0;
	} else {
		if (AK_UNLIKELY(!ak_op_setidx(R, ip->a, idx, R[ip->c]))) T_THROWN();
	}
	T_NEXT();
T_END

T_OP(LEN) R[ip->a].i = ak_op_len(R[ip->b].p); T_NEXT(); T_END

// ---- Maps ----

T_OP(NEWM)
	T_SAVE();
	ak_map *m = newm(co, (ak_kind)ip->b, (ak_kind)ip->c, (uint32_t)(fr->base + ip->d), (uint16_t)ip->imm.u32);
	T_RELOAD();
	setref(R, ip->a, m);
	T_NEXT();
T_END

T_OP(MGET)
	T_SAVE();
	void *v = fast_mget(R[ip->b].p, R[ip->c]);
	T_RELOAD();
	setref(R, ip->a, v);
	T_NEXT();
T_END

T_OP(MSET)
	ak_map *m = R[ip->a].p;
	T_SAVE();
	m = fast_mset(m, R[ip->b], R[ip->c]);
	T_RELOAD();
	R[ip->a].p = m;
	T_NEXT();
T_END

T_OP(MGETJ_SCALAR)
	T_SAVE();
	ak_mgetj_res r = fast_mgetj(R[ip->b].p, R[ip->c]);
	T_RELOAD();
	if (!r.found) T_JUMP_CHK(ip->imm.t, ip->d);
	R[ip->a] = r.v;
	T_NEXT();
T_END

T_OP(MGETJ_REF)
	T_SAVE();
	ak_mgetj_res r = fast_mgetj(R[ip->b].p, R[ip->c]);
	T_RELOAD();
	if (!r.found) T_JUMP_CHK(ip->imm.t, ip->d);
	setref(R, ip->a, ak_retain(r.v.p));
	T_NEXT();
T_END

// ---- Reactive / State / Async ----

T_OP(CELL)
	ak_val v = R[ip->b]; ak_retain_val(v, (ak_kind)ip->c);
	T_SAVE(); ak_val c = ak_vm_cell_new(v, (ak_kind)ip->c, NULL); T_RELOAD();
	setref(R, ip->a, c.p); T_NEXT();
T_END
T_OP(CELLK)
	ak_val v = R[ip->b]; ak_retain_val(v, (ak_kind)ip->c);
	T_SAVE(); ak_val c = ak_vm_cell_new(v, (ak_kind)ip->c, (ak_str *)ip->imm.p); T_RELOAD();
	setref(R, ip->a, c.p); T_NEXT();
T_END
T_OP(FOLLOWK)
	T_SAVE(); ak_val c = ak_vm_follow_new(R[ip->b].p, (ak_kind)ip->c, (ak_str *)ip->imm.p, ip->d != 0); T_RELOAD();
	T_CHECK_ERR(); setref(R, ip->a, c.p); T_NEXT();
T_END
T_OP(CGET)
	T_SAVE(); ak_val v = ak_vm_cell_get(R[ip->b].p, true); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CPEEK)
	T_SAVE(); ak_val v = ak_vm_cell_get(R[ip->b].p, false); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CSET)
	ak_val v = R[ip->b]; ak_retain_val(v, (ak_kind)fr->fn->kinds[ip->b]);
	T_SAVE(); ak_vm_cell_set(R[ip->a].p, v); T_RELOAD();
	T_CHECK_ERR(); T_NEXT();
T_END
T_OP(CTAKE)
	T_SAVE(); ak_val v = ak_vm_cell_take(R[ip->b].p); T_RELOAD();
	store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CPUT)
	ak_val v = R[ip->b];
	if (fr->fn->kinds[ip->b] == AK_K_REF) R[ip->b].p = NULL;
	T_SAVE(); ak_vm_cell_put(R[ip->a].p, v); T_RELOAD();
	T_CHECK_ERR(); T_NEXT();
T_END
T_OP(CPATH)
	const ak_str *path = (const ak_str *)ip->imm.p;
	T_SAVE(); ak_val v = ak_vm_cell_path(R[ip->b].p, (const uint8_t *)path->data, path->len, R + ip->c, false); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CLEN)
	const ak_str *path = (const ak_str *)ip->imm.p;
	T_SAVE(); ak_val v = ak_vm_cell_path(R[ip->b].p, (const uint8_t *)path->data, path->len, R + ip->c, true); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CPUTP)
	ak_val v = R[ip->b];
	if (fr->fn->kinds[ip->b] == AK_K_REF) R[ip->b].p = NULL;
	const ak_str *path = (const ak_str *)ip->imm.p;
	T_SAVE(); ak_vm_cell_putp(R[ip->a].p, v, (const uint8_t *)path->data, path->len, R + ip->c); T_RELOAD();
	T_CHECK_ERR(); T_NEXT();
T_END
T_OP(MEMO)
	T_SAVE(); ak_val m = ak_vm_memo_new(R[ip->b].p, (ak_kind)ip->c); T_RELOAD();
	setref(R, ip->a, m.p); T_NEXT();
T_END
T_OP(MREAD)
	T_SAVE(); ak_val v = ak_vm_memo_get(R[ip->b].p); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(ACCV)
	ak_val v = R[ip->b]; ak_retain_val(v, (ak_kind)ip->c);
	setref(R, ip->a, ak_vm_acc_value(v, (ak_kind)ip->c).p); T_NEXT();
T_END
T_OP(ACCF) setref(R, ip->a, ak_vm_acc_func(R[ip->b].p, (ak_kind)ip->c).p); T_NEXT(); T_END
T_OP(ACCC) setref(R, ip->a, ak_vm_acc_cell(R[ip->b].p).p); T_NEXT(); T_END
T_OP(AGET)
	T_SAVE(); ak_val v = ak_vm_acc_get(R[ip->b].p); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(ACCP)
	const ak_str *path = (const ak_str *)ip->imm.p;
	setref(R, ip->a, ak_vm_acc_path(R[ip->b].p, (const uint8_t *)path->data, path->len, R + ip->c, (ak_kind)ip->d).p); T_NEXT();
T_END
T_OP(AGETP)
	const ak_str *path = (const ak_str *)ip->imm.p;
	T_SAVE(); ak_val v = ak_vm_acc_getp(R[ip->b].p, (const uint8_t *)path->data, path->len, R + ip->c); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(CALLU)
	T_SAVE(); ak_val v = ak_vm_call_untracked(R[ip->b].p, R + ip->c, ip->d); T_RELOAD();
	T_CHECK_ERR(); store(fr->fn, R, ip->a, v); T_NEXT();
T_END
T_OP(UNTRACK) ak_vm_untrack_begin(co); T_NEXT(); T_END
T_OP(RETRACK) ak_vm_retrack(co, fr->udepth + ip->a); T_NEXT(); T_END
T_OP(EFFECT) T_SAVE(); ak_vm_effect(R[ip->a].p, false); T_RELOAD(); T_CHECK_ERR(); T_NEXT(); T_END
T_OP(RENDER) T_SAVE(); ak_vm_effect(R[ip->a].p, true); T_RELOAD(); T_CHECK_ERR(); T_NEXT(); T_END
T_OP(CLEANUP) ak_vm_cleanup(R[ip->a].p); T_NEXT(); T_END
T_OP(BATCH) T_SAVE(); ak_vm_batch(ip->a != 0); T_RELOAD(); T_CHECK_ERR(); T_NEXT(); T_END
T_OP(TASK)
	T_SAVE(); ak_val f = ak_op_task(R[ip->b].p); T_RELOAD();
	T_CHECK_ERR(); setref(R, ip->a, f.p); T_NEXT();
T_END
T_OP(AWAIT)
	ak_future *f = R[ip->b].p;
	int w = ak_vm_await(co, f);
	if (w < 0) T_UNWIND();
	if (w > 0) {
		fr->pc = fast_ip_pc(fr, ip);
		fr->ret_ip = NULL;
		return AK_RUN_SUSPEND;
	}
	ak_val v = ak_future_take(f);
	T_CHECK_ERR();
	store(fr->fn, R, ip->a, v);
	T_NEXT();
T_END
T_OP(YIELD)
	ak_vm_yield(co);
	T_SAVE();
	return AK_RUN_SUSPEND;
T_END

// ---- Optimizer ops & constant division ----

T_OP(ADDIS)
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->b].i, ip->imm.i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(SUBIS)
	int64_t v;
	if (AK_UNLIKELY(__builtin_sub_overflow(R[ip->b].i, ip->imm.i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(MULIS)
	int64_t v;
	if (AK_UNLIKELY(__builtin_mul_overflow(R[ip->b].i, ip->imm.i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	T_NEXT();
T_END

T_OP(DIVC_POW2)
	int64_t x = R[ip->b].i;
	int64_t bias = (x >> 63) & (ip->imm.i - 1);
	R[ip->a].i = (x + bias) >> ip->c;
	T_NEXT();
T_END

T_OP(MODC_POW2)
	int64_t x = R[ip->b].i;
	int64_t d = ip->imm.i;
	int64_t bias = (x >> 63) & (d - 1);
	R[ip->a].i = x - ((x + bias) & ~(d - 1));
	T_NEXT();
T_END

T_OP(DIVC_MAGIC) R[ip->a].i = fast_div_magic_noadd(R[ip->b].i, (const ak_div_magic *)ip->imm.p); T_NEXT(); T_END
T_OP(DIVC_MAGIC_ADD) R[ip->a].i = fast_div_magic_add(R[ip->b].i, (const ak_div_magic *)ip->imm.p); T_NEXT(); T_END
T_OP(MODC_MAGIC) R[ip->a].i = fast_mod_magic_noadd(R[ip->b].i, (const ak_div_magic *)ip->imm.p); T_NEXT(); T_END
T_OP(MODC_MAGIC_ADD) R[ip->a].i = fast_mod_magic_add(R[ip->b].i, (const ak_div_magic *)ip->imm.p); T_NEXT(); T_END
T_OP(DIVC_SLOW) R[ip->a].i = R[ip->b].i / ip->imm.i; T_NEXT(); T_END
T_OP(MODC_SLOW) R[ip->a].i = R[ip->b].i % ip->imm.i; T_NEXT(); T_END

T_OP(JLTI) if (R[ip->a].i < R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JLEI) if (R[ip->a].i <= R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JEQI) if (R[ip->a].i == R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JNEI) if (R[ip->a].i != R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JLTIS) if (R[ip->a].i < (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JLEIS) if (R[ip->a].i <= (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JGTIS) if (R[ip->a].i > (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JGEIS) if (R[ip->a].i >= (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JEQIS) if (R[ip->a].i == (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END
T_OP(JNEIS) if (R[ip->a].i != (int16_t)ip->b) T_JUMP_CHK(ip->imm.t, ip->d); T_NEXT(); T_END

T_OP(IDXF_SCALAR)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	const ak_struct *o = AK_VALS(arr)[idx].p;
	R[ip->a] = o->f[ip->d];
	T_NEXT();
T_END

T_OP(IDXF_REF)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	const ak_struct *o = AK_VALS(arr)[idx].p;
	setref(R, ip->a, ak_retain(o->f[ip->d].p));
	T_NEXT();
T_END

T_OP(SETIF_SCALAR)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_AB();
	if (AK_LIKELY(ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			o->f[ip->c] = R[ip->d];
			T_NEXT();
		}
	}
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, idx, ip->c, R[ip->d]))) T_THROWN();
	T_NEXT();
T_END

T_OP(SETIF_REF)
	if (AK_UNLIKELY(!ak_op_setif(R, ip->a, R[ip->b].i, ip->c, R[ip->d]))) T_THROWN();
	T_NEXT();
T_END

// ---- Superinstructions ----

// JGEIS a, imm, ->t; RET a (scalar function base case: fib!)
T_OP(JGEIS_RET_SCALAR)
	int64_t v = R[ip->a].i;
	if (v >= (int16_t)ip->b) T_JUMP(ip->imm.t);
	if (AK_UNLIKELY(fr->clos != NULL)) T_SLOW(ret_clos_scalar);
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (AK_UNLIKELY(boundary || nf == 0)) {
		co->out->i = v;
		return AK_RUN_RET;
	}
	fr--;
	R = co->regs + fr->base;
	if (AK_LIKELY(dst != 0xFFFF)) R[dst].i = v;
	T_RET_RESUME();
T_END

// JNEIS a, imm, ->t; GGET r, g, ref; RET r (make base case!)
T_OP(JNEIS_GGET_RET)
	if (R[ip->a].i != (int16_t)ip->b) T_JUMP(ip->imm.t);
	if (AK_UNLIKELY(fr->clos != NULL)) T_SLOW(ret_clos_jneis);
	ak_val v = {.p = ak_retain(fr->fn->mod->globals[ip->c].p)};
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (AK_UNLIKELY(boundary || nf == 0)) {
		*co->out = v;
		return AK_RUN_RET;
	}
	fr--;
	R = co->regs + fr->base;
	if (dst == 0xFFFF) ak_release(v.p);
	else setref(R, dst, v.p);
	T_RET_RESUME();
T_END

// SUBIS tmp(d), src(b), k(c); CALL dst(a), g(imm.p), tmp, 1 (scalar callee: fib!)
T_OP(SUBIS_CALL1)
	int64_t v;
	if (AK_UNLIKELY(__builtin_sub_overflow(R[ip->b].i, (int64_t)(int16_t)ip->c, &v))) T_OVERFLOW();
	const ak_func *g = (const ak_func *)ip->imm.p;
	uint32_t base = co->top, nf = co->nframes;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		nR[0].i = v;
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = 0;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(subis_call);
T_END

// SUBIS tmp(d), src(b), k(c); CALL dst(a), g(imm.p), tmp, 1 (1-int-arg callee with orefs: make!)
T_OP(SUBIS_CALL_INT1)
	int64_t v;
	if (AK_UNLIKELY(__builtin_sub_overflow(R[ip->b].i, (int64_t)(int16_t)ip->c, &v))) T_OVERFLOW();
	R[ip->d].i = v;
	const ak_func *g = (const ak_func *)ip->imm.p;
	uint32_t base = co->top, nf = co->nframes;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		const uint16_t *orefs = g->orefs;
		for (uint32_t j = 0, n = g->norefs; j < n; j++) nR[orefs[j]].p = NULL;
		nR[0].i = v;
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = 0;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(subis_call);
T_END

// ADDI a, b, c; RET a (scalar function: fib, check!)
T_OP(ADDI_RET_SCALAR)
	if (AK_UNLIKELY(fr->clos != NULL)) T_SLOW(ret_clos_addi);
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->b].i, R[ip->c].i, &v))) T_OVERFLOW();
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (AK_UNLIKELY(boundary || nf == 0)) {
		co->out->i = v;
		return AK_RUN_RET;
	}
	fr--;
	R = co->regs + fr->base;
	if (AK_LIKELY(dst != 0xFFFF)) R[dst].i = v;
	T_RET_RESUME();
T_END

// NEWS dst(a), shape(imm.p), base(b); CLR mask(c); RET dst (all orefs accounted for: make!)
T_OP(NEWS_MOVE_RET)
	const ak_shape *s = (const ak_shape *)ip->imm.p;
	ak_struct *o = ak_struct_new(s);
	uint16_t base = ip->b, mask = ip->c;
	const uint8_t *k = s->kinds;
	for (uint32_t i = 0, n = s->nfields; i < n; i++) {
		ak_val fv = R[base + i];
		o->f[i] = fv;
		if (k[i] == AK_K_REF) {
			if (mask & (1u << i)) R[base + i].p = NULL;
			else ak_retain(fv.p);
		}
	}
	if (AK_UNLIKELY(R[ip->a].p != NULL)) ak_release(R[ip->a].p);
	ak_closure *clos = fr->clos;
	bool boundary = fr->boundary;
	uint16_t dst = fr->dst;
	co->top = fr->base;
	uint32_t nf = --co->nframes;
	if (AK_UNLIKELY(clos != NULL)) ak_release(clos);
	if (AK_UNLIKELY(boundary || nf == 0)) {
		co->out->p = o;
		return AK_RUN_RET;
	}
	fr--;
	R = co->regs + fr->base;
	if (dst == 0xFFFF) ak_release(o);
	else setref(R, dst, o);
	T_RET_RESUME();
T_END

// MULIS tmp, b, d; ADDI a, c, tmp
T_OP(MULIS_ADDI)
	int64_t p, s;
	if (AK_UNLIKELY(__builtin_mul_overflow(R[ip->b].i, (int64_t)(int16_t)ip->d, &p))) T_OVERFLOW();
	R[ip->imm.u.k].i = p;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->c].i, p, &s))) T_OVERFLOW();
	R[ip->a].i = s;
	T_NEXT();
T_END

// ADDIK a, a, c; JLTI a, b, ->imm.t
T_OP(ADDIK_JLTI)
	int64_t v = (int64_t)((uint64_t)R[ip->a].i + (uint64_t)(int64_t)(int16_t)ip->c);
	R[ip->a].i = v;
	if (v < R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// ADDIS a, a, c; JLTI a, b, ->imm.t
T_OP(ADDIS_JLTI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->a].i, (int64_t)(int16_t)ip->c, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	if (v < R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// ADDIS a, a, c; JLEI a, b, ->imm.t
T_OP(ADDIS_JLEI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->a].i, (int64_t)(int16_t)ip->c, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	if (v <= R[ip->b].i) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// ADDI a, a, b; JLEI a, c, ->imm.t
T_OP(ADDI_JLEI)
	int64_t v;
	if (AK_UNLIKELY(__builtin_add_overflow(R[ip->a].i, R[ip->b].i, &v))) T_OVERFLOW();
	R[ip->a].i = v;
	if (v <= R[ip->c].i) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// SETIDX arr(a), idx(b), val(c); ADDI idx, idx, step(d); JLEI idx, lim(imm.u.k), ->self
T_OP(SETIDX_BOOL_LOOP)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	bool val = R[ip->c].i != 0;
	int64_t step = R[ip->d].i;
	int64_t lim = R[ip->imm.u.k].i;
	if (AK_LIKELY(!T_DBG_ON() && ak_unique(arr) && arr->elem == AK_E_BOOL &&
	              idx >= 0 && idx <= lim && (uint64_t)lim < (uint64_t)arr->len &&
	              step > 0 && step <= INT64_MAX - lim)) {
		bool *bp = AK_BOOLS(arr);
		do {
			bp[idx] = val;
			idx += step;
		} while (idx <= lim);
		R[ip->b].i = idx;
		T_NEXT();
	}
	T_SLOW(setidx_bool_loop);
T_END

// IDX tmp(a), arr(b), idx(c); JT tmp, ->imm.t (sieve outer scan!)
T_OP(IDX_BOOL_JT)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	int64_t b = AK_LIKELY(arr->elem == AK_E_BOOL) ? AK_BOOLS(arr)[idx] : AK_VALS(arr)[idx].i;
	R[ip->a].i = b;
	if (b) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// IDX tmp(a), arr(b), idx(c); JF tmp, ->imm.t
T_OP(IDX_BOOL_JF)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	int64_t b = AK_LIKELY(arr->elem == AK_E_BOOL) ? AK_BOOLS(arr)[idx] : AK_VALS(arr)[idx].i;
	R[ip->a].i = b;
	if (!b) T_JUMP_CHK(ip->imm.t, ip->d);
	T_NEXT();
T_END

// IDX tmp(a), arr(b), idx(c); JT tmp -> (ADDIS_JLEI idx, lim(d), 1 -> self) (bitmap/sieve scan!)
T_OP(IDX_BOOL_SCAN_T)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	int64_t lim = R[ip->d].i;
	if (AK_LIKELY(!T_DBG_ON() && arr->elem == AK_E_BOOL &&
	              idx >= 0 && idx <= lim && (uint64_t)lim < (uint64_t)arr->len && lim < INT64_MAX)) {
		const bool *bp = AK_BOOLS(arr);
		while (bp[idx]) {
			idx++;
			if (AK_UNLIKELY(idx > lim)) {
				R[ip->c].i = idx;
				R[ip->a].i = 1;
				T_NEXT_AT(ip->imm.t + 1);
			}
		}
		R[ip->c].i = idx;
		R[ip->a].i = 0;
		T_NEXT();
	}
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	int64_t b = AK_LIKELY(arr->elem == AK_E_BOOL) ? AK_BOOLS(arr)[idx] : AK_VALS(arr)[idx].i;
	R[ip->a].i = b;
	if (b) T_JUMP_CHK(ip->imm.t, 1);
	T_NEXT();
T_END

// IDXF t1, arr(b), i(c), field(imm.u.k); IDXF t2, arr, j(d), field; SUBF dst(a), t1, t2
T_OP(IDXF_SUBF)
	const ak_arr *arr = R[ip->b].p;
	int64_t i = R[ip->c].i, j = R[ip->d].i;
	uint32_t len = arr->len;
	if (AK_UNLIKELY((uint64_t)i >= (uint64_t)len)) T_RANGE_BC();
	if (AK_UNLIKELY((uint64_t)j >= (uint64_t)len)) T_RANGE_BD();
	const ak_val *items = AK_VALS(arr);
	const ak_struct *oi = items[i].p, *oj = items[j].p;
	uint32_t fld = ip->imm.u.k;
	R[ip->a].f = oi->f[fld].f - oj->f[fld].f;
	T_NEXT();
T_END

// 3x consecutive IDXF_SUBF on same (arr(a), i(b), j(c)), fields d..d+2 -> dsts u16[0..2] (nbody!)
T_OP(IDXF_SUBF3)
	const ak_arr *arr = R[ip->a].p;
	int64_t i = R[ip->b].i, j = R[ip->c].i;
	uint32_t len = arr->len;
	if (AK_UNLIKELY((uint64_t)i >= (uint64_t)len)) T_RANGE_AB();
	if (AK_UNLIKELY((uint64_t)j >= (uint64_t)len)) T_RANGE_AC();
	const ak_val *items = AK_VALS(arr);
	const ak_struct *oi = items[i].p, *oj = items[j].p;
	uint16_t f0 = ip->d;
	R[ip->imm.u16[0]].f = oi->f[f0].f - oj->f[f0].f;
	R[ip->imm.u16[1]].f = oi->f[f0 + 1].f - oj->f[f0 + 1].f;
	R[ip->imm.u16[2]].f = oi->f[f0 + 2].f - oj->f[f0 + 2].f;
	T_NEXT();
T_END

// IDXF tmp(imm.u16[1]), arr(b), idx(c), field(d); MULF dst(a), tmp, rhs(imm.u16[0]) [; MOV alias(u16[2]), dst]
T_OP(IDXF_MULF)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	const ak_struct *o = AK_VALS(arr)[idx].p;
	double fv = o->f[ip->d].f;
	double p = fv * R[ip->imm.u16[0]].f;
	R[ip->imm.u16[1]].f = fv;
	R[ip->a].f = p;
	uint16_t alias = ip->imm.u16[2];
	if (alias != 0xFFFF) R[alias].f = p;
	T_NEXT();
T_END

// IDXF t, arr(a), i(b), field(c); ADDF t, t, delta(d); SETIF arr, i, field, t
T_OP(IDXF_ADD_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double v = o->f[ip->c].f + R[ip->d].f;
			o->f[ip->c].f = v;
			R[ip->imm.u.k].f = v;
			T_NEXT();
		}
	}
	T_SLOW(setif_add);
T_END

// IDXF t, arr(a), i(b), field(c); SUBF t, t, delta(d); SETIF arr, i, field, t
T_OP(IDXF_SUB_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double v = o->f[ip->c].f - R[ip->d].f;
			o->f[ip->c].f = v;
			R[ip->imm.u.k].f = v;
			T_NEXT();
		}
	}
	T_SLOW(setif_sub);
T_END

// MULF t, x(d), y(u16[0]); IDXF v, arr(a), idx(b), fld(c); ADDF v, v, t; SETIF arr, idx, fld, v
T_OP(IDXF_MADD_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double p = R[ip->d].f * R[ip->imm.u16[0]].f;
			double v = o->f[ip->c].f + p;
			o->f[ip->c].f = v;
			R[ip->imm.u16[1]].f = p;
			R[ip->imm.u16[2]].f = v;
			T_NEXT();
		}
	}
	T_SLOW(setif_madd);
T_END

// MULF t, x(d), y(u16[0]); IDXF v, arr(a), idx(b), fld(c); SUBF v, v, t; SETIF arr, idx, fld, v
T_OP(IDXF_MSUB_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double p = R[ip->d].f * R[ip->imm.u16[0]].f;
			double v = o->f[ip->c].f - p;
			o->f[ip->c].f = v;
			R[ip->imm.u16[1]].f = p;
			R[ip->imm.u16[2]].f = v;
			T_NEXT();
		}
	}
	T_SLOW(setif_msub);
T_END

// 3x consecutive IDXF_MADD_SETIF_F on same (arr(a), idx(b)), fields c..c+2 (nbody!)
T_OP(IDXF_MADD3_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double m = R[ip->d].f;
			double y0 = R[ip->imm.u16[3]].f;
			uint16_t f0 = ip->c;
			o->f[f0].f     += R[ip->imm.u16[0]].f * y0;
			o->f[f0 + 1].f += R[ip->imm.u16[1]].f * m;
			o->f[f0 + 2].f += R[ip->imm.u16[2]].f * m;
			T_NEXT();
		}
	}
	T_SLOW(setif_madd3);
T_END

// 3x consecutive IDXF_MSUB_SETIF_F on same (arr(a), idx(b)), fields c..c+2 (nbody!)
T_OP(IDXF_MSUB3_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double m = R[ip->d].f;
			double y0 = R[ip->imm.u16[3]].f;
			uint16_t f0 = ip->c;
			o->f[f0].f     -= R[ip->imm.u16[0]].f * y0;
			o->f[f0 + 1].f -= R[ip->imm.u16[1]].f * m;
			o->f[f0 + 2].f -= R[ip->imm.u16[2]].f * m;
			T_NEXT();
		}
	}
	T_SLOW(setif_msub3);
T_END

// IDXF t1, arr(a), idx(b), fs(u16[0]); MULF t2, sc(c), t1; IDXF t3, arr, idx, fd(d); ADDF t3, t3, t2; SETIF arr, idx, fd, t3
T_OP(IDXF_FMA_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double s = o->f[ip->imm.u16[0]].f;
			double p = R[ip->c].f * s;
			double v = o->f[ip->d].f + p;
			o->f[ip->d].f = v;
			R[ip->imm.u16[1]].f = s;
			R[ip->imm.u16[2]].f = p;
			R[ip->imm.u16[3]].f = v;
			T_NEXT();
		}
	}
	T_SLOW(setif_fma);
T_END

// 3x consecutive IDXF_FMA_SETIF_F on same (arr(a), idx(b), sc(c)), fs=u16[0]..+2, fd=d..+2 (nbody!)
T_OP(IDXF_FMA3_SETIF_F)
	ak_arr *arr = R[ip->a].p;
	int64_t idx = R[ip->b].i;
	if (AK_LIKELY((uint64_t)idx < (uint64_t)arr->len && ak_unique(arr))) {
		ak_struct *o = AK_VALS(arr)[idx].p;
		if (AK_LIKELY(ak_unique(o))) {
			double sc = R[ip->c].f;
			uint16_t fs = ip->imm.u16[0], fd = ip->d;
			o->f[fd].f     += sc * o->f[fs].f;
			o->f[fd + 1].f += sc * o->f[fs + 1].f;
			double s2 = o->f[fs + 2].f;
			double p2 = sc * s2;
			double v2 = o->f[fd + 2].f + p2;
			o->f[fd + 2].f = v2;
			R[ip->imm.u16[1]].f = s2;
			R[ip->imm.u16[2]].f = p2;
			R[ip->imm.u16[3]].f = v2;
			T_NEXT();
		}
	}
	T_SLOW(setif_fma3);
T_END

// MULF tmp, x(b), y(c); ADDF dst(a), acc(d), tmp
T_OP(MULF_ADDF)
	double p = R[ip->b].f * R[ip->c].f;
	R[ip->imm.u.k].f = p;
	R[ip->a].f = R[ip->d].f + p;
	T_NEXT();
T_END

// MULF t1(u16[1]), x1(b), y1(c); MULF t2(u16[2]), x2(d), y2(u16[0]); ADDF dst(a), t1, t2
T_OP(MULF2_ADDF)
	double p1 = R[ip->b].f * R[ip->c].f;
	double p2 = R[ip->d].f * R[ip->imm.u16[0]].f;
	R[ip->imm.u16[1]].f = p1;
	R[ip->imm.u16[2]].f = p2;
	R[ip->a].f = p1 + p2;
	T_NEXT();
T_END

// MULF t(u16[0]), x(c), y(d); DIVF dst(a), num(b), t
T_OP(MULF_DIVF)
	double p = R[ip->c].f * R[ip->d].f;
	R[ip->imm.u16[0]].f = p;
	R[ip->a].f = R[ip->b].f / p;
	T_NEXT();
T_END

// [MOV c, b;] MOV d, b; CALLB a, math.sqrt, d, 1 (nbody!)
T_OP(MOV_SQRT)
	double x = R[ip->b].f;
	if (ip->c != 0xFFFF) R[ip->c].f = x;
	R[ip->d].f = x;
	R[ip->a].f = sqrt(x);
	T_NEXT();
T_END

// Fused arr.push(arr(a), val(b)) for scalar elements (sort!)
T_OP(ARRPUSH_SCALAR)
	ak_arr *arr = R[ip->a].p;
	if (AK_LIKELY(ak_arr_room(arr) && arr->elem == AK_E_VAL && ak_unique(arr) && R[ip->c].p == NULL)) {
		ak_change_range(arr->len, -1, true);
		AK_VALS(arr)[arr->len++] = R[ip->b];
		T_NEXT();
	}
	T_SLOW(arrpush_scalar);
T_END

// Fused arr.push(arr(a), val(b)) for ref elements (words!; d=1: move val without retain+release)
T_OP(ARRPUSH_REF)
	ak_arr *arr = R[ip->a].p;
	if (AK_LIKELY(ak_arr_room(arr) && arr->elem == AK_E_VAL && ak_unique(arr) && R[ip->c].p == NULL)) {
		ak_change_range(arr->len, -1, true);
		ak_val v = R[ip->b];
		if (ip->d) R[ip->b].p = NULL;
		else ak_retain(v.p);
		AK_VALS(arr)[arr->len++] = v;
		T_NEXT();
	}
	T_SLOW(arrpush_ref);
T_END

// IDX tmp(d), arr(b), idx(c); CALLI dst(a), ic(imm.p), tmp, 1; CLR tmp (iface!)
T_OP(IDX_CALLI_CLR)
	const ak_arr *arr = R[ip->b].p;
	int64_t idx = R[ip->c].i;
	if (AK_UNLIKELY((uint64_t)idx >= (uint64_t)arr->len)) T_RANGE_BC();
	void *obj = AK_VALS(arr)[idx].p;
	const ak_obj *o = obj;
	if (AK_LIKELY(obj != NULL && (o->tag == AK_TAG_STRUCT || o->tag == AK_TAG_ENUM) && R[ip->d].p == NULL)) {
		const ak_shape *s = ((const ak_struct *)o)->shape;
		ak_ic *ic = (ak_ic *)ip->imm.p;
		const ak_func *g = NULL;
		if (AK_LIKELY(atomic_load_explicit(&ic->shape[0], memory_order_acquire) == s)) g = ic->fn[0];
		else if (AK_LIKELY(atomic_load_explicit(&ic->shape[1], memory_order_acquire) == s)) g = ic->fn[1];
		if (AK_LIKELY(g != NULL)) {
			if (AK_LIKELY(g->leaf_kind != AK_LEAF_NONE)) {
				if (AK_LIKELY(ip->a != 0xFFFF)) R[ip->a] = fast_eval_leaf(g, obj);
				T_NEXT();
			}
			if (AK_LIKELY((g->fast_flags & AK_FF_SCALAR) && g->nparams == 1)) {
				uint32_t base = co->top, nf = co->nframes;
				if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
					fr->ret_ip = ip + 1;
					ak_val *nR = co->regs + base;
					nR[0].p = obj;
					co->top = base + g->nregs;
					ak_frame *nfr = fr + 1;
					co->nframes = nf + 1;
					nfr->fn = g;
					nfr->clos = NULL;
					nfr->ret_ip = NULL;
					nfr->base = base;
					nfr->udepth = co->nuntracks;
					nfr->dst = ip->a;
					nfr->boundary = 0;
					nfr->inout = 0;
					nfr->tscalar = 0;
					R = nR;
					fr = nfr;
					T_SWITCH(g->tcode);
					T_NEXT_AT(g->tcode);
				}
			}
		}
	}
	T_SLOW(idx_calli);
T_END

// GETF t1(d), r0, field(b); JNONE t1, ->skip(imm.t); MOVR t2, t1; CLR t1; CALL dst(a), g(c), t2, 1; CLR t2 (trees check!)
T_OP(GETF_JNONE_CALL1)
	if (AK_UNLIKELY(ip->d != 0xFFFF && R[ip->d].p != NULL)) T_SLOW(getf_jnone_call1);
	const ak_struct *obj = R[0].p;
	void *child = obj->f[ip->b].p;
	if (!child) T_JUMP(ip->imm.t);
	const ak_func *g = &fr->fn->mod->funcs[ip->c];
	uint32_t base = co->top, nf = co->nframes;
	if (AK_LIKELY(!AK_STRESS && nf < co->fcap && base + g->nregs < co->cap)) {
		fr->ret_ip = ip + 1;
		ak_val *nR = co->regs + base;
		uint8_t ts = 0;
		if (AK_LIKELY(g->fast_flags & AK_FF_TCODE_SCALAR)) {
			ts = 1;
		} else {
			const uint16_t *orefs = g->orefs;
			for (uint32_t j = 0, n = g->norefs; j < n; j++) nR[orefs[j]].p = NULL;
		}
		nR[0].p = child; // borrowed! (g has AK_FF_BORROW0)
		co->top = base + g->nregs;
		ak_frame *nfr = fr + 1;
		co->nframes = nf + 1;
		nfr->fn = g;
		nfr->clos = NULL;
		nfr->ret_ip = NULL;
		nfr->base = base;
		nfr->udepth = co->nuntracks;
		nfr->dst = ip->a;
		nfr->boundary = 0;
		nfr->inout = 0;
		nfr->tscalar = ts;
		R = nR;
		fr = nfr;
		T_SWITCH(g->tcode);
		T_NEXT_AT(g->tcode);
	}
	T_SLOW(getf_jnone_call1);
T_END

#if !AK_VM_TAILCALL
	default:
		ak_panic("vm: bad threaded op %u", ip->op);
	}
}
#endif

static int interp_run(ak_co *co, ak_val *out) {
	ak_frame *fr = &co->frames[co->nframes - 1];
	const ak_func *F = fr->fn;
	ak_val *R = co->regs + fr->base;
	const ak_tins *ip = fr->ret_ip ? fr->ret_ip : F->tcode + F->pc_to_tins[fr->pc];
	fr->ret_ip = NULL;
	ak_val *prev_out = co->out;
	co->out = out;
#if AK_VM_TAILCALL
	int st = ip->fn(ip, R, co, fr);
#else
	int st = interp_fast_switch(ip, R, co, fr);
#endif
	co->out = prev_out;
	return st;
}

#undef T_OP
#undef T_END
#undef T_NEXT_AT
#undef T_NEXT
#undef T_JUMP
#undef T_JUMP_CHK
#undef T_THROWN
#undef T_UNWIND
#undef T_RETHROW_GO
#undef T_SAVE
#undef T_RELOAD
#undef T_CHECK_ERR
#undef T_DBG_ON
#undef T_SWITCH
#undef T_SLOW
#undef T_OVERFLOW
#undef T_RANGE_BC
#undef T_RANGE_BD
#undef T_RANGE_AB
#undef T_RANGE_AC
#undef T_RET_RESUME

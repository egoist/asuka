// tcode.h: pre-decoded direct-threaded bytecode (ak_tins) for the VM.
//
// At module load time (ak_vm_prepare_module), each function's compact uint16_t
// bytecode stream is decoded once into an array of fixed-width ak_tins
// instructions with:
//   - Direct handler function pointers (musttail dispatch on Clang/GCC 15+) or
//     compact opcodes (computed-goto / switch fallback on other compilers/wasm).
//   - Direct pointers to callees (ak_func*), shapes (ak_shape*), builtins
//     (ak_builtin_fn), globals (ak_val*), immortal strings (ak_str*), jump
//     targets (const ak_tins*), 2-slot inline caches (ak_ic*), and precomputed
//     magic multipliers for constant integer division/modulo.
//   - Load-time type specialization (scalar vs ref vs bool) using f->kinds[].
//   - Load-time superinstructions fusing common adjacent patterns within a
//     basic block without changing the bytecode format or debugger semantics.
//
// 100% pure C17 data — no executable memory, no JIT, works on iOS, watchOS
// (arm64_32), Android, macOS, Windows, Linux, WebAssembly, and Fil-C.
#ifndef AK_VM_TCODE_H
#define AK_VM_TCODE_H

#include "base/base.h"
#include <stdatomic.h>

// Enable musttail continuation-passing dispatch where supported (Apple Clang
// on iOS/macOS, Android NDK Clang, Linux Clang/GCC 15+, Zig Clang).
#if !defined(AK_VM_SWITCH) && !defined(__wasm__) && !defined(__FILC__) && defined(__has_attribute)
#if __has_attribute(musttail)
#define AK_VM_TAILCALL 1
#endif
#endif
#ifndef AK_VM_TAILCALL
#define AK_VM_TAILCALL 0
#endif

// preserve_none calling convention (Clang 19+ / Apple Clang on arm64 & x86_64)
// gives every tail-called opcode handler maximum free scratch registers.
#if AK_VM_TAILCALL && defined(__clang__) && defined(__has_attribute)
#if __has_attribute(preserve_none) && (defined(__x86_64__) || defined(__aarch64__)) && !defined(__SANITIZE_ADDRESS__)
#define AK_VM_CC __attribute__((preserve_none))
#else
#define AK_VM_CC
#endif
#else
#define AK_VM_CC
#endif

struct ak_tins;
struct ak_co;
struct ak_frame;
struct ak_func;
struct ak_module;
struct ak_shape;
struct ak_str;
union ak_val;

typedef struct ak_tins ak_tins;

#if AK_VM_TAILCALL
typedef int (AK_VM_CC *ak_tins_fn)(const ak_tins *ip, union ak_val *R, struct ak_co *co, struct ak_frame *fr);
#endif

// Precomputed signed 64-bit constant division magic (Hacker's Delight Fig 10-1).
typedef struct ak_div_magic {
	int64_t magic;
	int64_t divisor;
	uint8_t shift;
	uint8_t add;
} ak_div_magic;

// 2-slot lock-free polymorphic inline cache for CALLI.
// Thread-safe across spawn/server workers via state-tagged shape pointer:
// NULL = empty, (const ak_shape*)1 = busy writing, else valid shape ptr.
typedef struct ak_ic {
	struct ak_str *name;
	_Atomic(const struct ak_shape *) shape[2];
	const struct ak_func *fn[2];
} ak_ic;

// Fixed-width pre-decoded threaded instruction (24 bytes on 64-bit & 32-bit).
struct ak_tins {
#if AK_VM_TAILCALL
	ak_tins_fn fn;
#else
	uint32_t op;
#endif
	uint16_t a, b, c, d;
	union {
		int64_t i;
		double f;
		const void *p;
		const ak_tins *t;
		int32_t off;
		uint32_t u32;
		uint16_t u16[4];
		struct {
			uint32_t k;
			uint32_t extra;
		} u;
	} imm;
};

// Fast specialization flags on ak_func (computed by ak_vm_prepare_module).
#define AK_FF_SCALAR       1  // 0 owned refs, !mut, !async, !ncap, !native, !resume
#define AK_FF_BORROW0      2  // param 0 is AK_K_REF, never written or returned directly
#define AK_FF_TCODE_SCALAR 4  // !mut, !async, !ncap, !native, !resume, and tcode writes 0 orefs

// Pure inlineable leaf expression kinds for 1-arg ref-receiver functions.
enum {
	AK_LEAF_NONE     = 0,
	AK_LEAF_GETF     = 1, // return r0->f[leaf_f0]
	AK_LEAF_KMULF_SQ = 2, // double x = r0->f[leaf_f0].f; return leaf_k.f * x * x (leaf_k=1.0 for x*x)
	AK_LEAF_MULF2    = 3, // return r0->f[leaf_f0].f * r0->f[leaf_f1].f
	AK_LEAF_ADDF2    = 4, // return r0->f[leaf_f0].f + r0->f[leaf_f1].f
	AK_LEAF_CONST    = 5, // return leaf_k
};

// Threaded opcodes (X-macro list so handlers table, enum, and switch stay in sync).
#define AK_TOP_LIST(X) \
	X(NOP) \
	X(MOV) \
	X(MOVR) \
	X(MOVR_MOVE) \
	X(CLR) \
	X(KINT) \
	X(KSMALL) \
	X(KFLOAT) \
	X(KSTR) \
	X(KNONE) \
	X(GGET_SCALAR) \
	X(GGET_REF) \
	X(GSET_SCALAR) \
	X(GSET_REF) \
	X(GTAKE) \
	X(ADDI) \
	X(SUBI) \
	X(MULI) \
	X(DIVI) \
	X(MODI) \
	X(NEGI) \
	X(WADDI) \
	X(WSUBI) \
	X(WMULI) \
	X(ADDIK) \
	X(EQI) \
	X(NEI) \
	X(LTI) \
	X(LEI) \
	X(BAND) \
	X(BOR) \
	X(BXOR) \
	X(BNOT) \
	X(SHL) \
	X(SHR) \
	X(POWI) \
	X(ADDN) \
	X(SUBN) \
	X(MULN) \
	X(DIVN) \
	X(MODN) \
	X(NEGN) \
	X(POWN) \
	X(SHLN) \
	X(SHRN) \
	X(LTU) \
	X(LEU) \
	X(WRAP) \
	X(CONVN) \
	X(CLAMPN) \
	X(F2N) \
	X(U2F) \
	X(ADDF) \
	X(SUBF) \
	X(MULF) \
	X(DIVF) \
	X(MODF) \
	X(POWF) \
	X(NEGF) \
	X(EQF) \
	X(NEF) \
	X(LTF) \
	X(LEF) \
	X(I2F) \
	X(F2I) \
	X(NOT) \
	X(EQ_SCALAR) \
	X(EQ_FLOAT) \
	X(EQ_REF) \
	X(NE_SCALAR) \
	X(NE_FLOAT) \
	X(NE_REF) \
	X(ISNONE) \
	X(CONCAT) \
	X(TOSTR) \
	X(INTERP) \
	X(LTS) \
	X(JMP) \
	X(JMP_BACK) \
	X(JT) \
	X(JF) \
	X(JNONE) \
	X(JSOME) \
	X(ISSHAPE) \
	X(CALL_SCALAR1) \
	X(CALL_SCALAR) \
	X(CALL_INT1) \
	X(CALL_FAST) \
	X(CALL_NATIVE) \
	X(CALLC) \
	X(CALLB_LEAF) \
	X(CALLB_SLOW) \
	X(CALLB_SQRT) \
	X(CALLB_BYTES_LEN) \
	X(CALLI_IC) \
	X(RET_SCALAR) \
	X(RET) \
	X(RET0) \
	X(THROW) \
	X(CATCH) \
	X(RETHROW) \
	X(CLOS) \
	X(CAP_SCALAR) \
	X(CAP_REF) \
	X(VBOX) \
	X(VGET_SCALAR) \
	X(VGET_REF) \
	X(VSET_SCALAR) \
	X(VSET_REF) \
	X(VTAKE) \
	X(NEWS) \
	X(NEWS_MOVE) \
	X(GETF_SCALAR) \
	X(GETF_REF) \
	X(SETF_SCALAR) \
	X(SETF_REF) \
	X(NEWE) \
	X(ECASE) \
	X(GETP_SCALAR) \
	X(GETP_REF) \
	X(BOX) \
	X(UNBOX) \
	X(NEWA) \
	X(IDX_SCALAR) \
	X(IDX_REF) \
	X(IDX_BOOL) \
	X(SETIDX_SCALAR) \
	X(SETIDX_REF) \
	X(SETIDX_BOOL) \
	X(LEN) \
	X(NEWM) \
	X(MGET) \
	X(MSET) \
	X(MGETJ_SCALAR) \
	X(MGETJ_REF) \
	X(CELL) \
	X(CELLK) \
	X(FOLLOWK) \
	X(CGET) \
	X(CPEEK) \
	X(CSET) \
	X(CTAKE) \
	X(CPUT) \
	X(CPATH) \
	X(CLEN) \
	X(CPUTP) \
	X(MEMO) \
	X(MREAD) \
	X(ACCV) \
	X(ACCF) \
	X(ACCC) \
	X(AGET) \
	X(ACCP) \
	X(AGETP) \
	X(CALLU) \
	X(UNTRACK) \
	X(RETRACK) \
	X(EFFECT) \
	X(RENDER) \
	X(CLEANUP) \
	X(BATCH) \
	X(TASK) \
	X(AWAIT) \
	X(YIELD) \
	X(ADDIS) \
	X(SUBIS) \
	X(MULIS) \
	X(DIVC_POW2) \
	X(MODC_POW2) \
	X(DIVC_MAGIC) \
	X(DIVC_MAGIC_ADD) \
	X(MODC_MAGIC) \
	X(MODC_MAGIC_ADD) \
	X(DIVC_SLOW) \
	X(MODC_SLOW) \
	X(JLTI) \
	X(JLEI) \
	X(JEQI) \
	X(JNEI) \
	X(JLTIS) \
	X(JLEIS) \
	X(JGTIS) \
	X(JGEIS) \
	X(JEQIS) \
	X(JNEIS) \
	X(IDXF_SCALAR) \
	X(IDXF_REF) \
	X(SETIF_SCALAR) \
	X(SETIF_REF) \
	/* Superinstructions */ \
	X(JGEIS_RET_SCALAR) \
	X(JNEIS_GGET_RET) \
	X(SUBIS_CALL1) \
	X(SUBIS_CALL_INT1) \
	X(ADDI_RET_SCALAR) \
	X(NEWS_MOVE_RET) \
	X(MULIS_ADDI) \
	X(ADDIK_JLTI) \
	X(ADDIS_JLTI) \
	X(ADDIS_JLEI) \
	X(ADDI_JLEI) \
	X(SETIDX_BOOL_LOOP) \
	X(IDX_BOOL_JT) \
	X(IDX_BOOL_JF) \
	X(IDX_BOOL_SCAN_T) \
	X(IDXF_SUBF) \
	X(IDXF_SUBF3) \
	X(IDXF_MULF) \
	X(IDXF_ADD_SETIF_F) \
	X(IDXF_SUB_SETIF_F) \
	X(IDXF_MADD_SETIF_F) \
	X(IDXF_MSUB_SETIF_F) \
	X(IDXF_MADD3_SETIF_F) \
	X(IDXF_MSUB3_SETIF_F) \
	X(IDXF_FMA_SETIF_F) \
	X(IDXF_FMA3_SETIF_F) \
	X(MULF_ADDF) \
	X(MULF2_ADDF) \
	X(MULF_DIVF) \
	X(MOV_SQRT) \
	X(ARRPUSH_SCALAR) \
	X(ARRPUSH_REF) \
	X(IDX_CALLI_CLR) \
	X(GETF_JNONE_CALL1)

enum {
#define AK_TOP_ENUM(name) AK_TOP_##name,
	AK_TOP_LIST(AK_TOP_ENUM)
#undef AK_TOP_ENUM
	AK_TOP__COUNT
};

#if AK_VM_TAILCALL
extern const ak_tins_fn ak_vm_handlers[AK_TOP__COUNT];
#endif

// ak_vm_prepare_module builds the pre-decoded threaded bytecode for m's functions.
void ak_vm_prepare_module(struct ak_module *m);
// ak_vm_free_tcode releases all threaded bytecode data owned by m.
void ak_vm_free_tcode(struct ak_module *m);

#endif

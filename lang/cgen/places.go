package cgen

import (
	bc "github.com/egoist/asuka/lang/bytecode"
)

// Places: how the C reaches elements and fields without the reference
// counting the bytecode's general form does.
//
// The bytecode reads a field of an array's element (xs[i].x) by
// retaining the element into a register (IDX), reading the field (GETF)
// and releasing it (CLR); it changes one (xs[i].x = v) by taking the
// element out of the array (IDX, then SETIDX of none: so that it's
// unique and changed in place), changing it (SETF) and putting it back
// (SETIDX, CLR), with a handler that puts it back if the change throws
// (lang/LOWERING.md, Changing values in place). The C does the same
// with less:
//
//   - a borrowed read: an element or a field read into a register that
//     only reads it (its fields, elements, length) before it's cleared,
//     on a straight path that calls nothing and changes nothing the
//     value is in, is a C pointer borrowed from its container (v<r>):
//     no retain, no release, and the register stays none, so an error
//     on the way releases nothing it doesn't own. A global only the
//     module's init writes (a file's let: stableGlobals) is borrowed
//     likewise, calls on the way or not: nothing changes it;
//   - a change in place: an element taken out, changed by SETFs and
//     put back with nothing on the way that can throw (so the handler
//     that puts it back is never reached) is changed where it is: the
//     array made unique, the element made unique in it, its fields set;
//   - moves: an element or a field taken out (read, then none put in
//     its place) is moved out, and one put back and cleared is moved
//     in: no retain and release of it.
//
// lang/ir's optimizer makes some of these single instructions: IDXF
// (IDX, GETF) reads an element's field, and SETIF (the take-out, SETF,
// the put back) changes one in place. They're planned as the forms they
// replace are: IDXF's result borrowed as a field's is, SETIF's array and
// element made unique and its index checked only where nothing on the
// path before has (facts), its value moved in when it's cleared after.
//
// Each is decided per instruction before the C is written (plan), on
// the bytecode's straight paths: from an instruction to the next while
// the next has no other way in (a label another jump targets, a
// handler, a resumption).

// plan is what the place analysis decided for a function's
// instructions, by index.
type plan struct {
	// borrow: the instruction (IDX, GETF, GETP, IDXF) reads into its register
	// a borrowed pointer, v<r>, not the register.
	borrow map[int]bool
	// inplace: the IDX is a change in place's: the element made unique
	// in the array, borrowed as v<r>.
	inplace map[int]bool
	// active: the registers borrowed as v<r> at the instruction (read
	// through it).
	active map[int][]int
	// skip: the instruction does nothing (a borrowed register's CLR, a
	// change in place's take-out and put-back).
	skip map[int]bool
	// direct: a SETF of a register borrowed for a change in place: set
	// in place, the struct unique already.
	direct map[int]bool
	// moveOut: the IDX or GETF moves the value out of its place (the
	// next instruction, which puts none there, is skipped); moveIn: the
	// SETIDX, SETF, SETIF or MOVR moves its source register (the next,
	// its CLR, is skipped). moveRegs: registers moved directly into a
	// NEWS/NEWE/NEWA constructor (their trailing CLRs are skipped).
	moveOut, moveIn map[int]bool
	moveRegs        map[int]map[int]bool
	// virt: the registers some instruction borrows (v<r> declared).
	virt map[int]bool
	// changes: the IDXF reads a field of an element that a SETIF further
	// on its straight path changes: it makes the array and the element
	// unique, as a change in place's IDX does, so that what follows reads
	// and writes them with nothing checked (and reads after the element
	// is made unique, as the change in place's GETFs do).
	changes map[int]bool
	// What's known before an IDX, SETIDX, SETIF or IDXF (flow.go): its
	// array is unique (unique), its index is in its range (inRange), the
	// element there is unique (uniqueElem); its checks are left out.
	unique, inRange, uniqueElem map[int]bool
	// hoists: what's made unique as a loop is entered (flow.go), by the
	// loop's first instruction.
	hoists map[int]*hoist
	// noOverflow: an ADDI, SUBI, MULI or their immediates' form that
	// can't overflow (flow.go): unchecked.
	noOverflow map[int]bool
	// noZeroDiv: a DIVI or MODI whose divisor is proved positive (neither
	// 0 nor -1); noNegShift: a SHL or SHR whose shift count is proved >= 0.
	noZeroDiv, noNegShift map[int]bool
}

// srcPos are the operands of an instruction that a borrowed register
// may be: read, never kept without a retain of its own.
var srcPos = map[string][]int{
	"GETF": {1}, "GETP": {1}, "IDX": {1}, "LEN": {1}, "ECASE": {1}, "ISNONE": {1}, "UNBOX": {1}, "MOVR": {1},
	"IDXF": {1}, "JNONE": {0}, "JSOME": {0},
}

// pureReadIntrinsics are CALLB builtins that read ref arguments in place
// without retaining, mutating, or throwing (handled inline by insn.go).
var pureReadIntrinsics = map[string]bool{
	"str.bytes_len": true, "str.equals": true, "str.compare": true,
	"str.contains": true, "str.has_prefix": true, "str.has_suffix": true,
	"os.put": true,
}

func isPureReadIntrinsic(m *bc.Module, in insn) bool {
	if bc.Ops[in.op].Name != "CALLB" {
		return false
	}
	a := in.args
	if a[1] >= len(m.Builtins) {
		return false
	}
	name := m.Builtins[a[1]]
	if !pureReadIntrinsics[name] {
		return false
	}
	it, ok := intrinsics[name]
	return ok && a[3] == len(it.args)
}

// pathOps are the instructions a borrowed register's path may have:
// none of them calls anything (that could change or free what it's
// borrowed from), or changes a value in place.
var pathOps = map[string]bool{
	"NOP": true, "MOV": true, "MOVR": true, "CLR": true, "KINT": true, "KSMALL": true, "KFLOAT": true, "KSTR": true, "KNONE": true,
	"ADDI": true, "SUBI": true, "MULI": true, "DIVI": true, "MODI": true, "NEGI": true, "WADDI": true, "WSUBI": true, "WMULI": true,
	"ADDIK": true, "EQI": true, "NEI": true, "LTI": true, "LEI": true, "BAND": true, "BOR": true, "BXOR": true, "BNOT": true,
	"SHL": true, "SHR": true, "ADDF": true, "SUBF": true, "MULF": true, "DIVF": true, "MODF": true, "NEGF": true,
	"EQF": true, "NEF": true, "LTF": true, "LEF": true, "I2F": true, "F2I": true, "NOT": true,
	"GETF": true, "GETP": true, "IDX": true, "LEN": true, "ECASE": true, "ISNONE": true, "UNBOX": true, "JMP": true,
	// The optimizer's (lang/ir).
	"ADDIS": true, "SUBIS": true, "MULIS": true, "DIVIS": true, "MODIS": true, "DIVIK": true, "MODIK": true, "IDXF": true,
	// The sized integers' and powers.
	"ADDN": true, "SUBN": true, "MULN": true, "DIVN": true, "MODN": true, "NEGN": true, "POWN": true, "POWI": true,
	"SHLN": true, "SHRN": true, "LTU": true, "LEU": true, "WRAP": true, "CONVN": true, "CLAMPN": true, "F2N": true,
	"U2F": true, "POWF": true,
}

// callOps are the calls a borrowed read's way may have when what it's
// borrowed from is a register of its own (analyze).
var callOps = map[string]bool{"CALL": true, "CALLB": true, "CALLC": true, "CALLI": true}

// quiet are the instructions that never throw, which a change in
// place's path may have (besides its SETFs).
var quiet = map[string]bool{
	"NOP": true, "MOV": true, "KINT": true, "KSMALL": true, "KFLOAT": true,
	"WADDI": true, "WSUBI": true, "WMULI": true, "ADDIK": true, "EQI": true, "NEI": true, "LTI": true, "LEI": true,
	"BAND": true, "BOR": true, "BXOR": true, "BNOT": true,
	"ADDF": true, "SUBF": true, "MULF": true, "DIVF": true, "MODF": true, "NEGF": true,
	"EQF": true, "NEF": true, "LTF": true, "LEF": true, "I2F": true, "F2I": true, "NOT": true,
	"GETF": true, "JMP": true,
	// The optimizer's divisions by a constant, never 0 or -1.
	"DIVIS": true, "MODIS": true, "DIVIK": true, "MODIK": true,
	// The sized integers' that can't throw.
	"LTU": true, "LEU": true, "WRAP": true, "CLAMPN": true, "F2N": true, "U2F": true, "POWF": true,
}

// branches are the instructions that jump or go on: a straight path
// ends at them.
var branches = map[string]bool{
	"JT": true, "JF": true, "JNONE": true, "JSOME": true, "MGETJ": true,
	// The optimizer's comparisons fused with their jumps.
	"JLTI": true, "JLEI": true, "JEQI": true, "JNEI": true,
	"JLTIS": true, "JLEIS": true, "JGTIS": true, "JGEIS": true, "JEQIS": true, "JNEIS": true,
}

// writes are the registers in writes: its destination (operand 0, a
// register, for every instruction but those that only read it), what a
// move takes out of (THROW's, CPUT's value), and a call's argument
// block, which the callee may change.
func writes(m *bc.Module, in insn) []int {
	d := bc.Ops[in.op]
	a := in.args
	var out []int
	switch d.Name {
	case "JT", "JF", "JNONE", "JSOME", "RET", "VSET", "CSET", "EFFECT", "RENDER", "CLEANUP", "GSET",
		"JLTI", "JLEI", "JEQI", "JNEI", "JLTIS", "JLEIS", "JGTIS", "JGEIS", "JEQIS", "JNEIS":
	case "CPUT", "CPUTP":
		out = append(out, a[1])
	default:
		if len(d.Operands) > 0 && d.Operands[0] == bc.Reg && a[0] != bc.None {
			out = append(out, a[0])
		}
	}
	if b, n := callBlock(m, in); n > 0 {
		for r := b; r < b+n; r++ {
			out = append(out, r)
		}
	}
	return out
}

// regs are every register in uses: its operands and its argument block,
// if it has one (a call's, a struct's fields, a closure's captures...).
func regs(m *bc.Module, in insn) []int {
	d := bc.Ops[in.op]
	a := in.args
	var out []int
	for k, o := range d.Operands {
		if o == bc.Reg && a[k] != bc.None {
			out = append(out, a[k])
		}
	}
	b, n := blockOf(m, in)
	for r := b; r < b+n; r++ {
		out = append(out, r)
	}
	return out
}

// blockOf is in's block of registers (its first and how many): a call's
// arguments, a struct's fields, a closure's captures...
func blockOf(m *bc.Module, in insn) (b, n int) {
	a := in.args
	switch bc.Ops[in.op].Name {
	case "CALL", "CALLB", "CALLC", "CALLU", "CALLI", "CLOS":
		b, n = a[2], a[3]
	case "NEWS":
		b, n = a[2], len(m.Shapes[a[1]].Fields)
	case "NEWE":
		if sh := &m.Shapes[a[1]]; a[2] < len(sh.Cases) {
			b, n = a[3], len(sh.Cases[a[2]].Fields)
		}
	case "NEWA":
		b, n = a[3], a[4]
	case "NEWM":
		b, n = a[3], 2*a[4]
	case "INTERP":
		b, n = a[1], a[2]
	case "CPATH", "CLEN", "CPUTP", "ACCP", "AGETP":
		b, n = a[3], pathArgs(m.Strings[a[2]])
	}
	return b, n
}

func has(rs []int, r int) bool {
	for _, x := range rs {
		if x == r {
			return true
		}
	}
	return false
}

// analyze plans f's places (ins, decoded; entries: the pcs control may
// come in at besides falling or jumping there: handlers, resumptions).
func analyze(m *bc.Module, f *bc.FuncDef, ins []insn, entries map[int]bool, stable []bool, stableLen []int, borrowed []bool, bodies []body, mutMethods map[string]bool, allowCallBorrow bool) *plan {
	pl := &plan{borrow: map[int]bool{}, inplace: map[int]bool{}, active: map[int][]int{}, skip: map[int]bool{},
		direct: map[int]bool{}, moveOut: map[int]bool{}, moveIn: map[int]bool{}, moveRegs: map[int]map[int]bool{}, virt: map[int]bool{},
		unique: map[int]bool{}, inRange: map[int]bool{}, uniqueElem: map[int]bool{}, changes: map[int]bool{},
		noOverflow: map[int]bool{}, noZeroDiv: map[int]bool{}, noNegShift: map[int]bool{}}
	n := len(ins)
	at := make(map[int]int, n) // pc → index
	for k, in := range ins {
		at[in.pc] = k
	}
	// How many ways each instruction is come to.
	preds := make([]int, n)
	for k, in := range ins {
		name := bc.Ops[in.op].Name
		if k+1 < n {
			switch name {
			case "JMP", "RET", "RET0", "THROW", "RETHROW":
			default:
				preds[k+1]++
			}
		}
		for o, kind := range bc.Ops[in.op].Operands {
			if kind == bc.Off {
				if t, ok := at[in.args[o]]; ok {
					preds[t]++
				}
			}
		}
	}
	for pc := range entries {
		if t, ok := at[pc]; ok {
			preds[t] += 2
		}
	}
	// next is the instruction a straight path goes on to from k, -1
	// when it ends (a branch, a return, a throw, an instruction come to
	// another way too).
	next := func(k int) int {
		in := ins[k]
		j := -1
		switch nm := bc.Ops[in.op].Name; {
		case nm == "JMP":
			if t, ok := at[in.args[0]]; ok {
				j = t
			}
		case branches[nm], nm == "RET", nm == "RET0", nm == "THROW", nm == "RETHROW":
		default:
			if k+1 < n {
				j = k + 1
			}
		}
		if j < 0 || preds[j] != 1 {
			return -1
		}
		return j
	}
	// Registers always none: references only ever cleared (lowering's
	// none, which a take-out puts in a place).
	none := make([]bool, len(f.Kinds))
	for r, k := range f.Kinds {
		none[r] = k == bc.KRef && r >= int(f.NParams)
	}
	for _, in := range ins {
		name := bc.Ops[in.op].Name
		for _, r := range writes(m, in) {
			if name != "KNONE" && name != "CLR" {
				none[r] = false
			}
		}
	}
	isNone := func(r int) bool { return r != bc.None && r < len(none) && none[r] }
	name := func(k int) string { return bc.Ops[ins[k].op].Name }
	src := func(k, r int) bool {
		// r is only in ins[k]'s source operands (srcPos), and in no
		// block.
		in := ins[k]
		pos := srcPos[name(k)]
		d := bc.Ops[in.op]
		for o, kind := range d.Operands {
			if kind == bc.Reg && in.args[o] == r {
				ok := false
				for _, p := range pos {
					if p == o {
						ok = true
					}
				}
				if !ok {
					return false
				}
			}
		}
		// In a block (not an operand)?
		cnt := 0
		for _, x := range regs(m, in) {
			if x == r {
				cnt++
			}
		}
		ops := 0
		for o, kind := range d.Operands {
			if kind == bc.Reg && in.args[o] == r {
				ops++
			}
		}
		return cnt == ops
	}
	taken := map[int]bool{} // instructions a change in place or a move has claimed

	// Changes in place, and their moves.
	for k := 0; k+1 < n; k++ {
		in := ins[k]
		if name(k) != "IDX" || taken[k] {
			continue
		}
		t, c, i := in.args[0], in.args[1], in.args[2]
		if t == bc.None || f.Kinds[t] != bc.KRef || t == c || t == i {
			continue
		}
		k1 := k + 1
		if preds[k1] != 1 || name(k1) != "SETIDX" {
			continue
		}
		if a := ins[k1].args; a[0] != c || a[1] != i || !isNone(a[2]) {
			continue
		}
		// The take-out; a change in place if its path is quiet and ends
		// with the put back.
		var path []int
		ok := false
		kp := -1
		for j := next(k1); j >= 0; j = next(j) {
			nm := name(j)
			a := ins[j].args
			if nm == "SETIDX" && a[0] == c && a[1] == i && a[2] == t {
				kp = j
				break
			}
			if nm == "SETF" && a[0] == t && a[2] != t && !has(regs(m, ins[j]), c) && !has(regs(m, ins[j]), i) {
				path = append(path, j)
				continue
			}
			if !quiet[nm] {
				break
			}
			ws := writes(m, ins[j])
			if has(ws, t) || has(ws, c) || has(ws, i) {
				break
			}
			rs := regs(m, ins[j])
			if has(rs, c) || (has(rs, t) && !(nm == "GETF" && src(j, t))) {
				break
			}
			path = append(path, j)
		}
		if kp >= 0 {
			kc := kp + 1
			if kc < n && preds[kc] == 1 && name(kc) == "CLR" && ins[kc].args[0] == t {
				ok = true
				pl.inplace[k] = true
				pl.virt[t] = true
				pl.skip[k1], pl.skip[kp], pl.skip[kc] = true, true, true
				for _, j := range path {
					if name(j) == "SETF" {
						pl.direct[j] = true
					}
					pl.active[j] = append(pl.active[j], t)
				}
				taken[k], taken[k1], taken[kp], taken[kc] = true, true, true, true
			}
		}
		if !ok {
			pl.moveOut[k] = true
			pl.skip[k1] = true
			taken[k], taken[k1] = true, true
		}
	}
	// Fields taken out (GETF, SETF of none), puts back (SETIDX or SETF
	// of a register, then its CLR), last-use MOVR + CLR moves, and
	// constructor moves (NEWS/NEWE/NEWA followed by CLRs of their ref inputs).
	isBorrowedParam := func(r int) bool { return r >= 0 && r < len(borrowed) && borrowed[r] }
	for k := 0; k+1 < n; k++ {
		if taken[k] {
			continue
		}
		a := ins[k].args
		switch name(k) {
		case "GETF":
			if taken[k+1] || preds[k+1] != 1 {
				continue
			}
			b := ins[k+1].args
			t, s, fi := a[0], a[1], a[2]
			if t != bc.None && f.Kinds[t] == bc.KRef && t != s && name(k+1) == "SETF" && b[0] == s && b[1] == fi && isNone(b[2]) {
				pl.moveOut[k] = true
				pl.skip[k+1] = true
				taken[k], taken[k+1] = true, true
			}
		case "SETIDX", "SETF", "SETIF":
			if taken[k+1] || preds[k+1] != 1 {
				continue
			}
			b := ins[k+1].args
			v := a[2]
			if name(k) == "SETIF" {
				v = a[3]
			}
			if f.Kinds[v] == bc.KRef && v != a[0] && (name(k) == "SETF" || v != a[1]) && !isBorrowedParam(v) && name(k+1) == "CLR" && b[0] == v {
				pl.moveIn[k] = true
				pl.skip[k+1] = true
				taken[k], taken[k+1] = true, true
			}
		case "MOVR":
			if taken[k+1] || preds[k+1] != 1 {
				continue
			}
			b := ins[k+1].args
			if a[0] != a[1] && !isBorrowedParam(a[1]) && name(k+1) == "CLR" && b[0] == a[1] {
				pl.moveIn[k] = true
				pl.skip[k+1] = true
				taken[k], taken[k+1] = true, true
			}
		case "NEWS", "NEWE", "NEWA":
			dst := a[0]
			if dst == bc.None {
				continue
			}
			var refRegs map[int]bool
			switch name(k) {
			case "NEWS":
				sh := &m.Shapes[a[1]]
				for i, fd := range sh.Fields {
					r := a[2] + i
					if fd.Kind == bc.KRef && r != dst && !isBorrowedParam(r) {
						if refRegs == nil {
							refRegs = map[int]bool{}
						}
						refRegs[r] = true
					}
				}
			case "NEWE":
				sh := &m.Shapes[a[1]]
				if a[2] < len(sh.Cases) && len(sh.Cases[a[2]].Fields) > 0 {
					for i, fd := range sh.Cases[a[2]].Fields {
						r := a[3] + i
						if fd.Kind == bc.KRef && r != dst && !isBorrowedParam(r) {
							if refRegs == nil {
								refRegs = map[int]bool{}
							}
							refRegs[r] = true
						}
					}
				}
			case "NEWA":
				if bc.Kind(a[1]&0xf) == bc.KRef && a[4] > 0 {
					for i := 0; i < a[4]; i++ {
						r := a[3] + i
						if r != dst && !isBorrowedParam(r) {
							if refRegs == nil {
								refRegs = map[int]bool{}
							}
							refRegs[r] = true
						}
					}
				}
			}
			if len(refRegs) == 0 {
				continue
			}
			var moved map[int]bool
			for j := k + 1; j < n && preds[j] == 1 && !taken[j] && name(j) == "CLR"; j++ {
				r := ins[j].args[0]
				if r == dst {
					break
				}
				if refRegs[r] {
					if moved == nil {
						moved = map[int]bool{}
					}
					moved[r] = true
					pl.skip[j] = true
					taken[j] = true
				}
			}
			if len(moved) > 0 {
				pl.moveRegs[k] = moved
				taken[k] = true
			}
		}
	}
	// Borrowed reads. A call on the way doesn't end one whose container
	// is a register of its own (not itself a borrowed read's, which a call
	// could change where it's borrowed from) that the call isn't given:
	// the container holds a reference to its value, so no one else
	// changes it in place (they'd copy it), nor frees it.
	borrowable := make([]bool, len(f.Kinds))
	for _, in := range ins {
		switch bc.Ops[in.op].Name {
		case "IDX", "GETF", "GETP", "IDXF", "GGET", "MOVR":
			if in.args[0] != bc.None {
				borrowable[in.args[0]] = true
			}
		}
	}
	// Check whether instruction j is a non-mutating sync CALL or CALLI
	// whose arguments are borrowed from the caller.
	safeBorrowCall := func(j int) bool {
		if !allowCallBorrow {
			return false
		}
		in := ins[j]
		a := in.args
		switch name(j) {
		case "CALL":
			if a[1] >= len(m.Funcs) || a[1] >= len(bodies) || bodies[a[1]] != syncBody {
				return false
			}
			callee := &m.Funcs[a[1]]
			return callee.Flags&bc.FMut == 0 && int(callee.NParams) <= maxValueParams
		case "CALLI":
			if a[1] >= len(m.Strings) || mutMethods[m.Strings[a[1]]] {
				return false
			}
			return a[3] <= maxValueParams
		}
		return false
	}
	// pureCallArg reports whether reg r in pureReadIntrinsic CALLB j is
	// only read in its argument block (and not written unless it's dst).
	pureIntrinsicOk := func(j, r int) bool {
		in := ins[j]
		a := in.args
		it := intrinsics[m.Builtins[a[1]]]
		if a[0] != bc.None && f.Kinds[a[0]] != it.ret {
			return false
		}
		for i, k := range it.args {
			if f.Kinds[a[2]+i] != k {
				return false
			}
		}
		return true
	}
	type actStep struct{ j, r int }
	type handoff struct {
		j      int
		from   int
		to     int
		clrIdx int
	}
	ownedRoot := map[int]bool{}
	for k := 0; k < n; k++ {
		if taken[k] {
			continue
		}
		nm := name(k)
		if nm != "IDX" && nm != "GETF" && nm != "GETP" && nm != "IDXF" && nm != "GGET" && nm != "MOVR" {
			continue
		}
		in := ins[k]
		t, c := in.args[0], in.args[1]
		if nm == "GGET" {
			// A stable global's: no register it's in (c, none) that the
			// way could write, and no call that could change it.
			if g := in.args[1]; g >= len(stable) || !stable[g] || bc.Kind(in.args[2]) != bc.KRef {
				continue
			}
			c = bc.None
		}
		if t == bc.None || f.Kinds[t] != bc.KRef || t == c || ((nm == "IDX" || nm == "IDXF") && t == in.args[2]) || ownedRoot[t] {
			continue
		}
		// Does c own a reference (not itself borrowed) or come from a
		// borrowed param / stable global?
		cOwned := c == bc.None || !pl.virt[c]
		rootSafe := c == bc.None || (!pl.virt[c] && (!borrowable[c] || isBorrowedParam(c)))
		var steps []actStep
		var hands []handoff
		cur := t
		end := -1 // the CLR that ends it, or the instruction that writes cur
		usedOwnedRoot := false
		j := next(k)
		for j >= 0 {
			nj := name(j)
			if pl.skip[j] {
				j = next(j)
				continue
			}
			if nj == "CLR" && ins[j].args[0] == cur {
				end = j
				break
			}
			// Allow handoff across a moveIn MOVR u, cur (followed by skipped CLR cur).
			if nj == "MOVR" && pl.moveIn[j] && ins[j].args[1] == cur && ins[j].args[0] != cur && ins[j].args[0] != c && !ownedRoot[ins[j].args[0]] && !has(pl.active[j], ins[j].args[0]) && c != bc.None && rootSafe {
				u := ins[j].args[0]
				steps = append(steps, actStep{j, cur})
				hands = append(hands, handoff{j: j, from: cur, to: u, clrIdx: j + 1})
				cur = u
				j = next(j)
				continue
			}
			// Allow JNONE cur -> target: on taken branch cur is NULL, which
			// matches r<cur>.p == NULL! Continue along the fallthrough edge.
			if nj == "JNONE" && ins[j].args[0] == cur && j+1 < n && preds[j+1] == 1 && !taken[j] {
				steps = append(steps, actStep{j, cur})
				j = j + 1
				continue
			}
			// Pure-read intrinsic CALLB (e.g. str.bytes_len, str.compare).
			if isPureReadIntrinsic(m, ins[j]) && pureIntrinsicOk(j, cur) && !taken[j] {
				a := ins[j].args
				if a[0] == c {
					break
				}
				steps = append(steps, actStep{j, cur})
				if a[0] == cur {
					end = j
					break
				}
				j = next(j)
				continue
			}
			// Non-mutating sync CALL / CALLI where cur is passed as a borrowed arg.
			if cOwned && safeBorrowCall(j) && !taken[j] && nm != "MOVR" {
				a := ins[j].args
				if a[0] == c {
					break
				}
				usedOwnedRoot = true
				steps = append(steps, actStep{j, cur})
				if a[0] == cur {
					end = j
					break
				}
				j = next(j)
				continue
			}
			// A stable global's way may have anything (c none): nothing
			// changes or frees it; what reads its register is checked
			// below.
			if !(c == bc.None || pathOps[nj] || callOps[nj] && cOwned) || taken[j] {
				break
			}
			if callOps[nj] && c != bc.None {
				usedOwnedRoot = true
			}
			ws := writes(m, ins[j])
			rs := regs(m, ins[j])
			if has(ws, c) || (has(rs, c) && !src(j, c)) {
				break
			}
			if has(rs, cur) && !src(j, cur) {
				break
			}
			if c == bc.None && (nj == "RET" || nj == "RET0") {
				// A mut fn's receiver (r0) goes back to the caller on return:
				// it must hold an owned reference, never a borrowed v0.
				if cur == 0 && f.Flags&bc.FMut != 0 {
					break
				}
				// A stable global's, to the function's end: its register,
				// none, is let go of there as nothing.
				end = j
				break
			}
			if has(ws, cur) {
				// Written: its last read (if it reads cur) is this one.
				if has(rs, cur) {
					steps = append(steps, actStep{j, cur})
				}
				end = j
				break
			}
			steps = append(steps, actStep{j, cur})
			j = next(j)
		}
		if end < 0 {
			continue
		}
		if usedOwnedRoot && c != bc.None {
			ownedRoot[c] = true
		}
		pl.borrow[k] = true
		pl.virt[t] = true
		for _, h := range hands {
			pl.moveIn[h.j] = false
			pl.borrow[h.j] = true
			pl.virt[h.to] = true
		}
		for _, st := range steps {
			pl.active[st.j] = append(pl.active[st.j], st.r)
		}
		if name(end) == "CLR" && ins[end].args[0] == cur {
			// Its register is none already: the CLR does nothing (and
			// may be on another borrowed register's path).
			pl.skip[end] = true
		}
	}
	pl.flow(m, f, ins, next, entries, stableLen)
	return pl
}

func filter(rs []int, r int) []int {
	var out []int
	for _, x := range rs {
		if x == r {
			out = append(out, x)
		}
	}
	return out
}

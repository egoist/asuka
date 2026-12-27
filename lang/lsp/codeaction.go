package lsp

import (
	"fmt"
	"path/filepath"
	"regexp"
	"strings"

	"github.com/egoist/asuka/lang/check"
	"github.com/egoist/asuka/lang/diag"
	"github.com/egoist/asuka/lang/syntax"
)

// Quick fixes: edits the editor can apply directly from diagnostics and
// the checked syntax tree.

var (
	didYouMean    = regexp.MustCompile(`(?:\(|:\s+)did you mean ([A-Za-z_][A-Za-z0-9_]*)\?`)
	deprecatedSty = regexp.MustCompile(`^write style: ([A-Za-z_][A-Za-z0-9_.]*):`)
)

func (s *server) codeAction(p *CodeActionParams) ([]CodeAction, error) {
	actions := []CodeAction{}
	if !wantsQuickFix(p.Context.Only) {
		return actions, nil
	}
	path := uriToPath(p.TextDocument.URI)
	src, err := s.readFile(path)
	if err != nil {
		return actions, nil
	}
	m := newMapper(src, s.utf8)
	fc, _ := s.fileAt(p.TextDocument.URI)
	if fc != nil && string(fc.m.src) != string(src) {
		// Stale tree compared to src: fall back to text-only fixes.
		fc = nil
	}

	seen := map[string]bool{}
	add := func(a CodeAction) {
		if seen[a.Title] {
			return
		}
		seen[a.Title] = true
		actions = append(actions, a)
	}
	edit := func(title string, d Diagnostic, preferred bool, rg Range, text string) {
		add(CodeAction{
			Title:       title,
			Kind:        "quickfix",
			Diagnostics: []Diagnostic{d},
			IsPreferred: preferred,
			Edit:        &WorkspaceEdit{Changes: map[string][]TextEdit{p.TextDocument.URI: {{Range: rg, NewText: text}}}},
		})
	}

	for _, d := range p.Context.Diagnostics {
		a, b := m.offset(d.Range.Start), m.offset(d.Range.End)
		if a < 0 || a > len(src) {
			continue
		}
		if b < a || b > len(src) {
			b = a
		}

		// 1. Misspelled name / member / prop / event ("did you mean X?").
		if mm := didYouMean.FindStringSubmatch(d.Message); mm != nil {
			if a < b && wordEnd(src, a) == b && string(src[a:b]) != mm[1] {
				edit("Change to "+mm[1], d, true, d.Range, mm[1])
			}
		}

		// 2. Code-specific AST and syntax quick fixes.
		switch d.Code {
		case diag.UndefinedName.Name:
			s.fixMissingImport(fc, m, src, path, a, b, d, edit)
		case diag.MissingTry.Name:
			fixMissingTry(fc, m, a, d, edit)
		case diag.MissingAwait.Name:
			fixMissingAwait(m, a, d, edit)
		case diag.AwaitOutsideAsync.Name:
			fixMakeAsync(fc, m, src, a, d, edit)
		case diag.UnhandledError.Name:
			fixAddThrows(fc, m, a, d, edit)
		case diag.NotAssignable.Name:
			fixNotAssignable(fc, m, src, a, d, edit)
		case diag.NonExhaustiveMatch.Name:
			fixNonExhaustiveMatch(fc, m, src, a, d, edit)
		case diag.DeprecatedSyntax.Name:
			fixDeprecatedStyle(src, a, b, d, edit)
		case diag.SyntaxError.Name, diag.NoSuchOperator.Name:
			fixSyntaxHabit(m, src, a, b, d, edit)
		}
	}
	return actions, nil
}

func wantsQuickFix(only []string) bool {
	if len(only) == 0 {
		return true
	}
	for _, k := range only {
		if k == "" || k == "quickfix" || strings.HasPrefix(k, "quickfix.") {
			return true
		}
	}
	return false
}

// ---------------------------------------------------------------------
// Auto-import missing package

func (s *server) fixMissingImport(fc *fileCtx, m *mapper, src []byte, path string, a, b int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	if a >= b {
		return
	}
	// Either `json.encode(x)` (range covers `json`, followed by `.`) or
	// `time.Time` (range covers `time.Time`).
	tok := string(src[a:b])
	pkgName := ""
	if i := strings.IndexByte(tok, '.'); i > 0 {
		pkgName = tok[:i]
	} else if wordEnd(src, a) == b && b < len(src) && src[b] == '.' {
		pkgName = tok
	}
	if pkgName == "" {
		return
	}

	imported := map[string]bool{}
	if fc != nil && fc.file != nil {
		for _, imp := range fc.file.Imports {
			imported[imp.PathString()] = true
		}
	}

	var matches []string
	for _, cand := range importablePackages(filepath.Dir(path)) {
		if imported[cand.path] {
			continue
		}
		if defaultPkgName(cand.path) == pkgName {
			matches = append(matches, cand.path)
		}
	}
	if len(matches) == 0 {
		return
	}

	insOff, prefix, suffix := importInsertPoint(fc, src)
	insPos := m.position(insOff)
	insRange := Range{Start: insPos, End: insPos}
	preferred := len(matches) == 1
	for _, impPath := range matches {
		edit("Import "+impPath, d, preferred, insRange, prefix+"import "+impPath+suffix)
	}
}

func defaultPkgName(impPath string) string {
	if i := strings.LastIndexByte(impPath, '/'); i >= 0 {
		return impPath[i+1:]
	}
	return impPath
}

// importInsertPoint returns the byte offset and surrounding newlines for
// inserting a new import statement into src.
func importInsertPoint(fc *fileCtx, src []byte) (off int, prefix, suffix string) {
	if fc != nil && fc.file != nil && len(fc.file.Imports) > 0 {
		last := fc.file.Imports[len(fc.file.Imports)-1]
		end := fc.offset(last.End)
		for end < len(src) && src[end] != '\n' {
			end++
		}
		if end < len(src) && src[end] == '\n' {
			return end + 1, "", "\n"
		}
		return len(src), "\n", "\n"
	}
	// No imports yet: place at the top of the file (after a leading
	// header comment block separated by a blank line, if any).
	if fc != nil && fc.file != nil && len(fc.file.Decls) > 0 {
		if tr := syntax.TriviaOf(fc.file.Decls[0]); tr != nil && len(tr.Leading) > 1 {
			first := tr.Leading[0]
			if len(first.List) > 0 {
				c := first.List[len(first.List)-1]
				end := fc.offset(c.End())
				for end < len(src) && src[end] != '\n' {
					end++
				}
				if end < len(src) {
					return end + 1, "\n", "\n"
				}
			}
		}
	}
	return 0, "", "\n\n"
}

// ---------------------------------------------------------------------
// try / await / async / throws

func fixMissingTry(fc *fileCtx, m *mapper, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	ins := a
	if fc != nil && fc.file != nil {
		// If the call is already awaited (`await f()`), `try` goes before
		// `await` (`try await f()`), not between them.
		pos := syntax.Pos(fc.file.File.Base() + a)
		path := pathTo(fc.file, pos)
		for i := len(path) - 1; i >= 0; i-- {
			if u, ok := path[i].(*syntax.UnaryExpr); ok && u.Op == syntax.AWAIT {
				if uOff := fc.offset(u.Start); uOff >= 0 && uOff <= a {
					ins = uOff
				}
				break
			}
			if _, ok := path[i].(*syntax.CallExpr); !ok {
				if i < len(path)-1 {
					break
				}
			}
		}
	}
	p := m.position(ins)
	rg := Range{Start: p, End: p}
	edit("Add 'try'", d, true, rg, "try ")
	edit("Add 'try?'", d, false, rg, "try? ")
}

func fixMissingAwait(m *mapper, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	p := m.position(a)
	rg := Range{Start: p, End: p}
	if strings.Contains(d.Message, "try await") {
		edit("Add 'try await'", d, true, rg, "try await ")
		edit("Add 'try? await'", d, false, rg, "try? await ")
		return
	}
	edit("Add 'await'", d, true, rg, "await ")
}

func fixMakeAsync(fc *fileCtx, m *mapper, src []byte, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	if fc == nil || fc.file == nil {
		return
	}
	if strings.Contains(d.Message, "peek") {
		return
	}
	fn := enclosingFunc(fc, a)
	if fn == nil || fn.Async.IsValid() || fn.Native.IsValid() || fn.Extern.IsValid() || (fn.Body == nil && fn.Value == nil) || fn.Name == nil {
		return
	}
	var ins int
	if fn.Mut.IsValid() {
		ins = fc.offset(fn.Mut)
	} else {
		var ok bool
		ins, ok = fnKeywordOffset(fc, src, fn)
		if !ok {
			return
		}
	}
	p := m.position(ins)
	edit(fmt.Sprintf("Make '%s' async", fn.Name.Name), d, true, Range{Start: p, End: p}, "async ")
}

func fixAddThrows(fc *fileCtx, m *mapper, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	if fc == nil || fc.file == nil {
		return
	}
	fn := enclosingFunc(fc, a)
	if fn == nil || fn.Throws.IsValid() || fn.Native.IsValid() || fn.Extern.IsValid() || (fn.Body == nil && fn.Value == nil) || fn.Params == nil || !fn.Params.End.IsValid() || fn.Name == nil {
		return
	}
	ins := fc.offset(fn.Params.End)
	if ins < 0 {
		return
	}
	p := m.position(ins)
	edit(fmt.Sprintf("Add 'throws' to '%s'", fn.Name.Name), d, true, Range{Start: p, End: p}, " throws")
}

// enclosingFunc is the FuncDecl directly enclosing byte offset a, or nil
// if a closure, handler, task, effect, component, test, shader or
// interface sits in between.
func enclosingFunc(fc *fileCtx, a int) *syntax.FuncDecl {
	pos := syntax.Pos(fc.file.File.Base() + a)
	path := pathTo(fc.file, pos)
	for i := len(path) - 1; i >= 0; i-- {
		switch n := path[i].(type) {
		case *syntax.FuncDecl:
			if i > 0 {
				switch path[i-1].(type) {
				case *syntax.ShaderDecl, *syntax.InterfaceDecl:
					return nil
				}
			}
			return n
		case *syntax.LambdaExpr, *syntax.OnHandler, *syntax.TaskDecl, *syntax.EffectDecl,
			*syntax.ComponentDecl, *syntax.ScreenDecl, *syntax.StoreDecl,
			*syntax.AppDecl, *syntax.TestDecl, *syntax.BenchDecl, *syntax.PreviewDecl:
			return nil
		}
	}
	return nil
}

// fnKeywordOffset finds the byte offset of the `fn` keyword in fn's
// header.
func fnKeywordOffset(fc *fileCtx, src []byte, fn *syntax.FuncDecl) (int, bool) {
	start := fc.offset(fn.Start)
	end := fc.offset(fn.Name.Start)
	if start < 0 || end > len(src) || start >= end {
		return 0, false
	}
	header := src[start:end]
	for i := 0; i+2 <= len(header); i++ {
		if header[i] == 'f' && header[i+1] == 'n' {
			beforeOK := i == 0 || !isWordByte(header[i-1])
			afterOK := i+2 == len(header) || !isWordByte(header[i+2])
			if beforeOK && afterOK {
				return start + i, true
			}
		}
	}
	return 0, false
}

// ---------------------------------------------------------------------
// not-assignable: let -> var, fn -> mut fn

func fixNotAssignable(fc *fileCtx, m *mapper, src []byte, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	if fc == nil || fc.file == nil {
		return
	}
	if strings.Contains(d.Message, "declare it mut fn") {
		fn := enclosingFunc(fc, a)
		if fn == nil || fn.Mut.IsValid() || fn.Static.IsValid() || fn.Name == nil {
			return
		}
		ins, ok := fnKeywordOffset(fc, src, fn)
		if !ok {
			return
		}
		p := m.position(ins)
		edit(fmt.Sprintf("Make '%s' mut fn", fn.Name.Name), d, true, Range{Start: p, End: p}, "mut ")
		return
	}
	if !strings.Contains(d.Message, "a let") {
		return
	}
	pos := syntax.Pos(fc.file.File.Base() + a)
	path := pathTo(fc.file, pos)
	var ident *syntax.Ident
	for i := len(path) - 1; i >= 0; i-- {
		if id, ok := path[i].(*syntax.Ident); ok {
			ident = id
			break
		}
	}
	if ident == nil {
		return
	}
	v, ok := fc.info.Uses[ident].(*check.Var)
	if !ok || v.Mutable || v.Kind != check.LocalVar {
		return
	}
	// Find the local LetDecl in this file declaring v.
	var found *syntax.LetDecl
	syntax.Walk(walkFunc(func(n syntax.Node) bool {
		if found != nil {
			return false
		}
		if ld, ok := n.(*syntax.LetDecl); ok && ld.Keyword == syntax.LET && ld.Else == nil {
			if bp, ok := ld.Pattern.(*syntax.BindPat); ok && bp.Name.Start == v.Pos() {
				found = ld
				return false
			}
		}
		return true
	}), fc.file)
	if found == nil {
		return
	}
	off := fc.offset(found.Start)
	if off < 0 || off+3 > len(src) || string(src[off:off+3]) != "let" {
		return
	}
	edit(fmt.Sprintf("Change 'let %s' to 'var'", v.Name()), d, true, m.rng(off, off+3), "var")
}

type walkFunc func(syntax.Node) bool

func (f walkFunc) Visit(n syntax.Node) syntax.Visitor {
	if n == nil || !f(n) {
		return nil
	}
	return f
}

// ---------------------------------------------------------------------
// non-exhaustive-match: add missing arms

func fixNonExhaustiveMatch(fc *fileCtx, m *mapper, src []byte, a int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	if fc == nil || fc.file == nil {
		return
	}
	pos := syntax.Pos(fc.file.File.Base() + a)
	path := pathTo(fc.file, pos)
	var matchNode syntax.Node
	var lbrace, rbrace syntax.Pos
	var arms []*syntax.MatchArm
	for i := len(path) - 1; i >= 0; i-- {
		switch n := path[i].(type) {
		case *syntax.MatchStmt:
			matchNode, lbrace, rbrace, arms = n, n.Lbrace, n.Rbrace, n.Arms
		case *syntax.MatchExpr:
			matchNode, lbrace, rbrace, arms = n, n.Lbrace, n.Rbrace, n.Arms
		}
		if matchNode != nil {
			break
		}
	}
	if matchNode == nil || !rbrace.IsValid() {
		return
	}
	mi := fc.info.Matches[matchNode]
	if mi == nil {
		return
	}
	var pats []string
	seenPat := map[string]bool{}
	for _, w := range mi.Missing {
		if w == "the rest" || w == "…" {
			w = "_"
		}
		if !seenPat[w] {
			seenPat[w] = true
			pats = append(pats, w)
		}
	}
	if len(pats) == 0 {
		pats = []string{"_"}
	}

	lbraceOff := fc.offset(lbrace)
	rbraceOff := fc.offset(rbrace)
	if lbraceOff < 0 || rbraceOff < lbraceOff || rbraceOff > len(src) {
		return
	}
	matchIndent := lineIndent(src, fc.offset(matchNode.Range().Start))
	armIndent := matchIndent + "  "
	if len(arms) > 0 {
		lastStart := fc.offset(arms[len(arms)-1].Range().Start)
		if isLineStartIndent(src, lastStart) {
			armIndent = lineIndent(src, lastStart)
		}
	}

	var buf strings.Builder
	insOff := rbraceOff
	multiline := strings.ContainsRune(string(src[lbraceOff:rbraceOff]), '\n')
	if multiline && isLineStartIndent(src, rbraceOff) {
		// Insert at the start of the closing brace's line so indentation
		// matches the existing arms cleanly.
		insOff = lineStartOffset(src, rbraceOff)
		for _, pat := range pats {
			buf.WriteString(armIndent + pat + " => { }\n")
		}
	} else {
		buf.WriteByte('\n')
		for _, pat := range pats {
			buf.WriteString(armIndent + pat + " => { }\n")
		}
		buf.WriteString(matchIndent)
	}

	title := "Add missing match cases"
	if len(pats) == 1 && pats[0] == "_" {
		title = "Add '_' arm"
	}
	p := m.position(insOff)
	edit(title, d, true, Range{Start: p, End: p}, buf.String())
}

func lineStartOffset(src []byte, off int) int {
	for off > 0 && src[off-1] != '\n' {
		off--
	}
	return off
}

func lineIndent(src []byte, off int) string {
	ls := lineStartOffset(src, off)
	i := ls
	for i < len(src) && (src[i] == ' ' || src[i] == '\t') {
		i++
	}
	return string(src[ls:i])
}

func isLineStartIndent(src []byte, off int) bool {
	ls := lineStartOffset(src, off)
	for i := ls; i < off; i++ {
		if src[i] != ' ' && src[i] != '\t' {
			return false
		}
	}
	return true
}

// ---------------------------------------------------------------------
// Deprecated syntax and newcomer syntax habits

func fixDeprecatedStyle(src []byte, a, b int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	mm := deprecatedSty.FindStringSubmatch(d.Message)
	if mm == nil || a >= b {
		return
	}
	text := string(src[a:b])
	if rest, ok := strings.CutPrefix(text, "style "); ok {
		edit("Change to 'style: "+mm[1]+"'", d, true, d.Range, "style: "+strings.TrimLeft(rest, " \t"))
	}
}

var habitWordFixes = []struct {
	from   string
	to     string
	needle string
}{
	{"const", "let", "there's no const: write let"},
	{"val", "let", "there's no val: write let"},
	{"function", "fn", "there's no function: write fn"},
	{"func", "fn", "there's no func: write fn"},
	{"fun", "fn", "there's no fun: write fn"},
	{"def", "fn", "there's no def: write fn"},
	{"class", "struct", "there's no class: write struct"},
	{"export", "pub", "there's no export: write pub"},
	{"public", "pub", "there's no public: write pub"},
	{"and", "&&", "there's no and operator: write &&"},
	{"or", "||", "there's no or operator: write ||"},
}

func fixSyntaxHabit(m *mapper, src []byte, a, b int, d Diagnostic, edit func(string, Diagnostic, bool, Range, string)) {
	for _, f := range habitWordFixes {
		if strings.Contains(d.Message, f.needle) && a+len(f.from) <= len(src) && string(src[a:a+len(f.from)]) == f.from {
			edit("Change '"+f.from+"' to '"+f.to+"'", d, true, m.rng(a, a+len(f.from)), f.to)
			return
		}
	}
	switch {
	case strings.Contains(d.Message, "there's no === operator: write =="):
		if a+3 <= len(src) && string(src[a:a+3]) == "===" {
			edit("Change '===' to '=='", d, true, m.rng(a, a+3), "==")
		}
	case strings.Contains(d.Message, "there's no !== operator: write !="):
		if a+3 <= len(src) && string(src[a:a+3]) == "!==" {
			edit("Change '!==' to '!='", d, true, m.rng(a, a+3), "!=")
		}
	case strings.Contains(d.Message, "there's no not operator: write !x"):
		if a+3 <= len(src) && string(src[a:a+3]) == "not" {
			end := a + 3
			if end < len(src) && src[end] == ' ' {
				end++
			}
			edit("Change 'not' to '!'", d, true, m.rng(a, end), "!")
		}
	}
}

package lsp

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func codeActionsFor(t *testing.T, c *client, uri string, ds []Diagnostic, only ...string) []CodeAction {
	t.Helper()
	var p CodeActionParams
	p.TextDocument.URI = uri
	if len(ds) > 0 {
		p.Range = ds[0].Range
	}
	p.Context.Diagnostics = ds
	p.Context.Only = only
	var actions []CodeAction
	if err := c.call("textDocument/codeAction", &p, &actions); err != nil {
		t.Fatal(err)
	}
	return actions
}

func findAction(t *testing.T, actions []CodeAction, title string) CodeAction {
	t.Helper()
	for _, a := range actions {
		if a.Title == title {
			return a
		}
	}
	var titles []string
	for _, a := range actions {
		titles = append(titles, a.Title)
	}
	t.Fatalf("no code action %q in %v", title, titles)
	return CodeAction{}
}

// applyAndCheck applies action's edit to text, pushes it to the server
// and waits for zero diagnostics, verifying the quick fix produces
// valid code.
func applyAndCheck(t *testing.T, c *client, uri string, version int, text string, a CodeAction) string {
	t.Helper()
	if a.Edit == nil || len(a.Edit.Changes[uri]) == 0 {
		t.Fatalf("action %q has no edit for %s", a.Title, uri)
	}
	fixed := applyEdits(text, a.Edit.Changes[uri])
	c.change(uri, version, fixed)
	c.waitDiags(uri, noDiags)
	return fixed
}

func TestCodeActionMissingImport(t *testing.T) {
	root := t.TempDir()
	// Also put a sibling package ./model beside main.asuka.
	modelDir := filepath.Join(root, "model")
	if err := os.MkdirAll(modelDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(modelDir, "item.asuka"), []byte("pub struct Item { pub name: string }\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	c := newClient(t, root)

	// 1. No existing imports: inserts at top of file with blank line.
	text := `fn encode(s: string) -> string {
  return json.encode(s)
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("unknown name json"))
	actions := codeActionsFor(t, c, uri, ds)
	a := findAction(t, actions, "Import std/json")
	if !a.IsPreferred {
		t.Errorf("expected Import std/json to be preferred")
	}
	fixed := applyAndCheck(t, c, uri, 2, text, a)
	if !strings.HasPrefix(fixed, "import std/json\n\nfn encode") {
		t.Errorf("unexpected import placement:\n%s", fixed)
	}

	// 2. Existing import + type position (`time.Time`) and sibling package (`./model`).
	text2 := `import std/json

fn describe(t: time.Time, x: model.Item) -> string {
  return json.encode(x.name) + "{t.year()}"
}
`
	c.change(uri, 3, text2)
	ds = c.waitDiags(uri, hasDiag("time isn't an imported package"))
	aTime := findAction(t, codeActionsFor(t, c, uri, ds), "Import std/time")
	text3 := applyEdits(text2, aTime.Edit.Changes[uri])
	if !strings.HasPrefix(text3, "import std/json\nimport std/time\n\nfn describe") {
		t.Errorf("unexpected second import placement:\n%s", text3)
	}
	c.change(uri, 4, text3)
	ds = c.waitDiags(uri, func(ds []Diagnostic) bool {
		return len(ds) == 1 && strings.Contains(ds[0].Message, "model isn't an imported package")
	})
	aModel := findAction(t, codeActionsFor(t, c, uri, ds), "Import ./model")
	applyAndCheck(t, c, uri, 5, text3, aModel)
}

func TestCodeActionTryAndAwait(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)

	// 1. Missing `try` on a throwing call.
	text := `enum Fail: Error { boom }
fn risky() throws -> int { throw Fail.boom }
fn caller() throws -> int {
  return risky()
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("call it with try"))
	actions := codeActionsFor(t, c, uri, ds)
	findAction(t, actions, "Add 'try?'")
	fixed := applyAndCheck(t, c, uri, 2, text, findAction(t, actions, "Add 'try'"))
	if !strings.Contains(fixed, "return try risky()") {
		t.Errorf("unexpected fixed code:\n%s", fixed)
	}

	// 2. Missing `try` on an already-awaited call -> `try await`, not `await try`.
	text2 := `enum Fail: Error { boom }
async fn fetch() throws -> int {
  await sleep(1ms)
  throw Fail.boom
}
async fn caller() throws -> int {
  return await fetch()
}
`
	c.change(uri, 3, text2)
	ds = c.waitDiags(uri, hasDiag("call it with try"))
	fixed2 := applyAndCheck(t, c, uri, 4, text2, findAction(t, codeActionsFor(t, c, uri, ds), "Add 'try'"))
	if !strings.Contains(fixed2, "return try await fetch()") {
		t.Errorf("expected `try await fetch()`, got:\n%s", fixed2)
	}

	// 3. Missing `try await` on an async+throwing call.
	text3 := `enum Fail: Error { boom }
async fn fetch() throws -> int {
  await sleep(1ms)
  throw Fail.boom
}
async fn caller() throws -> int {
  return fetch()
}
`
	c.change(uri, 5, text3)
	ds = c.waitDiags(uri, hasDiag("try await"))
	actions = codeActionsFor(t, c, uri, ds)
	findAction(t, actions, "Add 'try? await'")
	fixed3 := applyAndCheck(t, c, uri, 6, text3, findAction(t, actions, "Add 'try await'"))
	if !strings.Contains(fixed3, "return try await fetch()") {
		t.Errorf("expected `try await fetch()`, got:\n%s", fixed3)
	}

	// 4. Missing `await` on an async-only call.
	text4 := `async fn slow() -> int {
  await sleep(1ms)
  return 1
}
async fn caller() -> int {
  return slow()
}
`
	c.change(uri, 7, text4)
	ds = c.waitDiags(uri, hasDiag("await it"))
	fixed4 := applyAndCheck(t, c, uri, 8, text4, findAction(t, codeActionsFor(t, c, uri, ds), "Add 'await'"))
	if !strings.Contains(fixed4, "return await slow()") {
		t.Errorf("expected `await slow()`, got:\n%s", fixed4)
	}
}

func TestCodeActionAsyncAndThrows(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)

	// 1. Make `pub fn` async.
	text := `pub fn waitOne() -> int {
  await sleep(1ms)
  return 1
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("async"))
	a := findAction(t, codeActionsFor(t, c, uri, ds), "Make 'waitOne' async")
	fixed := applyAndCheck(t, c, uri, 2, text, a)
	if !strings.Contains(fixed, "pub async fn waitOne()") {
		t.Errorf("expected `pub async fn waitOne()`, got:\n%s", fixed)
	}

	// 2. Add `throws` to enclosing function.
	text2 := `enum Fail: Error { boom }
fn risky() throws -> int { throw Fail.boom }
pub fn run(x: int) -> int {
  return try risky() + x
}
`
	c.change(uri, 3, text2)
	ds = c.waitDiags(uri, hasDiag("throws"))
	a2 := findAction(t, codeActionsFor(t, c, uri, ds), "Add 'throws' to 'run'")
	fixed2 := applyAndCheck(t, c, uri, 4, text2, a2)
	if !strings.Contains(fixed2, "pub fn run(x: int) throws -> int") {
		t.Errorf("expected `pub fn run(x: int) throws -> int`, got:\n%s", fixed2)
	}

	// 3. Do NOT offer Make async when await is inside peek of an async fn or inside an effect.
	text3 := `component A {
  state x = 0
  effect {
    let _ = x
    await sleep(1ms)
  }
}
`
	c.change(uri, 5, text3)
	ds = c.waitDiags(uri, hasDiag("effect"))
	for _, act := range codeActionsFor(t, c, uri, ds) {
		if strings.Contains(act.Title, "async") {
			t.Errorf("should not suggest Make async inside effect: %+v", act)
		}
	}
}

func TestCodeActionNotAssignable(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)

	// 1. Local `let` -> `var`.
	text := `fn count() -> int {
  let total = 0
  total += 1
  return total
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("it's a let"))
	a := findAction(t, codeActionsFor(t, c, uri, ds), "Change 'let total' to 'var'")
	fixed := applyAndCheck(t, c, uri, 2, text, a)
	if !strings.Contains(fixed, "var total = 0") {
		t.Errorf("expected `var total = 0`, got:\n%s", fixed)
	}

	// 1b. Mutating method on local `let` -> `var`.
	text1b := `fn grow() -> [int] {
  let xs = [1, 2]
  xs.push(3)
  return xs
}
`
	c.change(uri, 3, text1b)
	ds = c.waitDiags(uri, hasDiag("call push on xs"))
	a1b := findAction(t, codeActionsFor(t, c, uri, ds), "Change 'let xs' to 'var'")
	fixed1b := applyAndCheck(t, c, uri, 4, text1b, a1b)
	if !strings.Contains(fixed1b, "var xs = [1, 2]") {
		t.Errorf("expected `var xs = [1, 2]`, got:\n%s", fixed1b)
	}

	// 2. Non-mut struct method -> `mut fn`.
	text2 := `struct Counter {
  n: int
  pub fn inc() {
    n += 1
  }
}
`
	c.change(uri, 5, text2)
	ds = c.waitDiags(uri, hasDiag("mut fn"))
	a2 := findAction(t, codeActionsFor(t, c, uri, ds), "Make 'inc' mut fn")
	fixed2 := applyAndCheck(t, c, uri, 6, text2, a2)
	if !strings.Contains(fixed2, "pub mut fn inc()") {
		t.Errorf("expected `pub mut fn inc()`, got:\n%s", fixed2)
	}
}

func TestCodeActionNonExhaustiveMatch(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)

	// 1. Enum match statement missing two cases.
	text := `enum State {
  idle
  loading
  done(int)
}

fn handle(s: State) {
  match s {
    .idle => { }
  }
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("match doesn't cover"))
	a := findAction(t, codeActionsFor(t, c, uri, ds), "Add missing match cases")
	fixed := applyAndCheck(t, c, uri, 2, text, a)
	if !strings.Contains(fixed, "    .loading => { }\n") || !strings.Contains(fixed, "    .done => { }\n") {
		t.Errorf("unexpected missing match cases:\n%s", fixed)
	}

	// 2. Int match -> Add '_' arm.
	text2 := `fn classify(n: int) {
  match n {
    0 => { }
  }
}
`
	c.change(uri, 3, text2)
	ds = c.waitDiags(uri, hasDiag("match doesn't cover"))
	a2 := findAction(t, codeActionsFor(t, c, uri, ds), "Add '_' arm")
	fixed2 := applyAndCheck(t, c, uri, 4, text2, a2)
	if !strings.Contains(fixed2, "    _ => { }\n") {
		t.Errorf("unexpected wildcard arm:\n%s", fixed2)
	}
}

func TestCodeActionSyntaxHabitsAndDidYouMean(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)
	uri := filepath.Join(root, "a.asuka")
	version := 1

	cases := []struct {
		name  string
		src   string
		match string
		title string
		want  string
	}{
		{"const", "fn f() -> int {\n  const x = 1\n  return x\n}\n", "no const", "Change 'const' to 'let'", "let x = 1"},
		{"function", "function add(a: int, b: int) -> int { return a + b }\n", "no function", "Change 'function' to 'fn'", "fn add("},
		{"class", "class Point { x: int }\n", "no class", "Change 'class' to 'struct'", "struct Point"},
		{"export", "export fn hi() -> int = 1\n", "no export", "Change 'export' to 'pub'", "pub fn hi()"},
		{"strict-eq", "fn eq(a: int, b: int) -> bool = a === b\n", "no === operator", "Change '===' to '=='", "a == b"},
		{"strict-neq", "fn neq(a: int, b: int) -> bool = a !== b\n", "no !== operator", "Change '!==' to '!='", "a != b"},
		{"and", "fn both(a: bool, b: bool) -> bool = a and b\n", "no and operator", "Change 'and' to '&&'", "a && b"},
		{"or", "fn either(a: bool, b: bool) -> bool = a or b\n", "no or operator", "Change 'or' to '||'", "a || b"},
		{"not", "fn inv(a: bool) -> bool = not a\n", "no not operator", "Change 'not' to '!'", "= !a"},
		{"null", "fn empty() -> string? = null\n", "did you mean none?", "Change to none", "= none"},
		{"field-pat", "struct P { x: int }\nfn f(p: P) -> int = match p { P(xx: 1) => 1; _ => 0 }\n", "did you mean x?", "Change to x", "P(x: 1)"},
	}

	for i, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if i == 0 {
				uri = c.openText(uri, tc.src)
			} else {
				version++
				c.change(uri, version, tc.src)
			}
			ds := c.waitDiags(uri, hasDiag(tc.match))
			a := findAction(t, codeActionsFor(t, c, uri, ds), tc.title)
			version++
			fixed := applyAndCheck(t, c, uri, version, tc.src, a)
			if !strings.Contains(fixed, tc.want) {
				t.Errorf("got:\n%s\nwant substring %q", fixed, tc.want)
			}
		})
	}
}

func TestCodeActionDeprecatedStyleAndTags(t *testing.T) {
	root := t.TempDir()
	c := newClient(t, root)
	text := `style card { padding: 8 }
component A {
  View {
    style card
    Text("hi")
  }
}
`
	uri := c.openText(filepath.Join(root, "a.asuka"), text)
	ds := c.waitDiags(uri, hasDiag("write style: card"))
	if len(ds[0].Tags) != 1 || ds[0].Tags[0] != diagTagDeprecated {
		t.Errorf("expected deprecated tag [2], got %v", ds[0].Tags)
	}
	actions := codeActionsFor(t, c, uri, ds)
	a := findAction(t, actions, "Change to 'style: card'")
	fixed := applyAndCheck(t, c, uri, 2, text, a)
	if !strings.Contains(fixed, "style: card") {
		t.Errorf("unexpected fixed code:\n%s", fixed)
	}

	// Context.Only filtering: non-quickfix requests return nothing.
	c.change(uri, 3, text)
	ds = c.waitDiags(uri, hasDiag("write style: card"))
	if got := codeActionsFor(t, c, uri, ds, "source.organizeImports"); len(got) != 0 {
		t.Errorf("expected no actions for source.organizeImports, got %+v", got)
	}
}

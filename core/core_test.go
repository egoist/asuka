// The C core's tests. TestC builds each
// core/test/*_test.c with the whole core and the fake host, under
// AddressSanitizer and UndefinedBehaviorSanitizer, and runs it:
//
//	go test ./core              every C test
//	go test ./core -run Layout  core/test/layout_test.c alone
//	go test ./core -run TestC/Layout -update-known
//	                            its Chrome fixtures' known failures,
//	                            rewritten (core/test/testdata/css)
package core_test

import (
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"testing"

	"github.com/egoist/asuka/internal/cbuild"
	"github.com/egoist/asuka/lang/bytecode"
	"github.com/egoist/asuka/lang/compile"
)

var updateKnown = flag.Bool("update-known", false, "rewrite core/test/testdata/css/known_failures.txt (TestC/Layout)")

func TestC(t *testing.T) {
	t.Parallel()
	runCTests(t, cTestBuild{diags: []bool{false, true}, sanitize: true})
}

// TestCStress runs the C tests again on a core built with AK_STRESS
// (vm_int.h): a coroutine's registers and frames moved at every frame
// pushed, so a pointer into them kept across code that may push one is
// a use after free AddressSanitizer reports. Release diagnostics only:
// what it looks for doesn't depend on them.
func TestCStress(t *testing.T) {
	t.Parallel()
	if runtime.GOOS == "windows" {
		t.Skip("no AddressSanitizer on Windows")
	}
	runCTests(t, cTestBuild{extra: []string{"-DAK_STRESS=1"}, diags: []bool{false}, sanitize: true})
}

// TestCFilC runs the C tests on a core built with Fil-C (fil-c.org: a
// clang whose every pointer carries a capability, its libc and heap its
// own, garbage collected), which ASUKA_FILC names (its build/bin/clang;
// Linux on x86_64 or ARM64): any use after free, out-of-bounds access or
// pointer made from an integer panics where it's done, freed memory
// reused or not, which AddressSanitizer catches only while its
// quarantine holds the block. With AK_STRESS, so a pointer kept into a
// coroutine's moved stacks is one; on the C library's allocator
// (AK_ALLOC_SYSTEM: Fil-C's is the heap that knows what's freed).
func TestCFilC(t *testing.T) {
	t.Parallel()
	cc := os.Getenv("ASUKA_FILC")
	if cc == "" {
		t.Skip("ASUKA_FILC (Fil-C's clang) not set")
	}
	runCTests(t, cTestBuild{cc: &cbuild.Compiler{Path: cc}, extra: []string{"-DAK_STRESS=1", "-DAK_ALLOC_SYSTEM=1"}, diags: []bool{false}})
}

// cTestBuild says how runCTests builds the C tests.
type cTestBuild struct {
	cc       *cbuild.Compiler // nil: cbuild.Find's
	extra    []string         // more flags
	diags    []bool           // each test run with the run-time diagnostics off (false), on (true), or both
	sanitize bool             // ASan and UBSan (not on Windows)
}

// runCTests builds the core and each core/test/*_test.c as b says and
// runs each test once with each of b.diags: with the run-time
// diagnostics off (false), as a release build's core, and on (true), as
// a development build's (rfcs/0015). The objects come from the build
// cache; the tests, each a process of its own, and their runs with each
// of diags run at once.
func runCTests(t *testing.T, b cTestBuild) {
	var cc cbuild.Compiler
	if b.cc != nil {
		cc = *b.cc
	} else {
		var err error
		if cc, err = cbuild.Find(); err != nil {
			t.Skip(err)
		}
	}
	extra, diags := b.extra, b.diags
	sanitize := b.sanitize && runtime.GOOS != "windows"
	root, _ := filepath.Abs(".")
	srcs, err := cbuild.Sources(root, true)
	if err != nil {
		t.Fatal(err)
	}
	flags := append(append(cbuild.Includes(root), "-g", "-O1", "-fno-omit-frame-pointer", "-DAK_TEST=1"), extra...)
	if sanitize {
		flags = append(flags, "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined")
	}
	flags = append(append([]string{}, cbuild.Flags...), flags...)
	tmp := t.TempDir()
	core, err := cc.CompileCached(srcs, flags)
	if err != nil {
		t.Fatal(err)
	}
	objs := cbuild.Paths(core)
	modules := compileModules(t, tmp)
	tests, _ := filepath.Glob(filepath.Join(root, "test", "*_test.c"))
	for _, src := range tests {
		name := strings.TrimSuffix(filepath.Base(src), "_test.c")
		t.Run(strings.ToUpper(name[:1])+name[1:], func(t *testing.T) {
			t.Parallel()
			test, err := cc.CompileCached([]string{src}, flags)
			if err != nil {
				t.Fatal(err)
			}
			obj := cbuild.Paths(test)
			exe := filepath.Join(tmp, name+"_test")
			link := []string{"-lm"}
			if sanitize {
				link = append(link, "-fsanitize=address,undefined")
			}
			if err := cc.Link(append(obj, objs...), exe, link); err != nil {
				t.Fatal(err)
			}
			// The tests, the allocation counts among them, hold for
			// both a release build's core and a development build's.
			outs := make([][]byte, len(diags))
			errs := make([]error, len(diags))
			var wg sync.WaitGroup
			for i, diag := range diags {
				cmd := exec.Command(exe)
				cmd.Dir = filepath.Join(root, "test")
				cmd.Env = append(os.Environ(), "ASUKA_ROOT="+filepath.Dir(root), "AK_TEST_MODULES="+modules)
				if diag {
					cmd.Env = append(cmd.Env, "AK_TEST_DIAG=1")
				}
				if testing.Verbose() {
					cmd.Env = append(cmd.Env, "T_VERBOSE=1")
				}
				if *updateKnown && !diag && extra == nil {
					cmd.Env = append(cmd.Env, "ASUKA_UPDATE_KNOWN=1")
				}
				wg.Add(1)
				go func() {
					defer wg.Done()
					outs[i], errs[i] = cmd.CombinedOutput()
				}()
			}
			wg.Wait()
			for i, diag := range diags {
				if errs[i] != nil || testing.Verbose() {
					t.Logf("diagnostics %v:\n%s", diag, outs[i])
				}
				if errs[i] != nil {
					t.Errorf("diagnostics %v: %v", diag, errs[i])
				}
			}
		})
	}
}

// compileModules compiles each core/test/testdata/modules/*.asuka, a
// package of one file, as asuka dev does (not optimized: its locals named
// for the debugger), into dir/modules/<name>.akb: the modules C tests
// load (AK_TEST_MODULES names the directory).
func compileModules(t *testing.T, dir string) string {
	out := filepath.Join(dir, "modules")
	if err := os.MkdirAll(out, 0o755); err != nil {
		t.Fatal(err)
	}
	srcs, _ := filepath.Glob(filepath.Join("test", "testdata", "modules", "*.asuka"))
	for _, p := range srcs {
		b, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		name := filepath.Base(p)
		res := compile.Files(map[string][]byte{name: b}, &compile.Options{NoOptimize: true, Debug: true, NoCatalogs: true, NoTests: true})
		if err := res.Err(); err != nil {
			t.Fatalf("%s: %v", p, err)
		}
		if err := os.WriteFile(filepath.Join(out, strings.TrimSuffix(name, ".asuka")+".akb"), res.Module.Encode(), 0o644); err != nil {
			t.Fatal(err)
		}
		if spec, err := os.ReadFile(strings.TrimSuffix(p, ".asuka") + ".evals"); err == nil {
			compileEvals(t, res.Module, string(spec), filepath.Join(out, strings.TrimSuffix(name, ".asuka")))
		}
	}
	return out
}

// compileEvals compiles a module's <name>.evals, the expressions a C test
// evaluates in its frames, as asuka dev's debugger does: into stem.akx,
// the module's extension, and stem.evals, a line an expression: its
// name, the frame's function and pc, the extension's function, the
// locals it takes, and its value's descriptor.
func compileEvals(t *testing.T, m *bytecode.Module, spec, stem string) {
	e := m.Evaluator.(*compile.Evaluator)
	var out strings.Builder
	var ext []byte
	for _, line := range strings.Split(spec, "\n") {
		if line = strings.TrimSpace(line); line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		f := strings.SplitN(line, " ", 5)
		if len(f) < 5 {
			t.Fatalf("evals: %q", line)
		}
		want, _ := strconv.Atoi(f[2])
		fn, pc := -1, uint32(0)
		for i, d := range m.Funcs {
			if d.Name != f[1] {
				continue
			}
			for _, l := range d.Lines {
				if int(l.Line) == want {
					fn, pc = i, l.PC
					break
				}
			}
		}
		if fn < 0 {
			t.Fatalf("evals: no %s at line %d", f[1], want)
		}
		mode := map[string]compile.EvalMode{"value": compile.EvalValue, "cond": compile.EvalCond, "log": compile.EvalLog}[f[3]]
		fr, err := e.Compile(uint32(fn), pc, f[4], mode)
		if err != nil {
			t.Fatalf("evals: %s: %v", f[0], err)
		}
		ext = fr.Ext
		fmt.Fprintf(&out, "%s %d %d %d %s %d", f[0], fn, pc, fr.Func, fr.Desc, len(fr.Params))
		for _, p := range fr.Params {
			fmt.Fprintf(&out, " %d", p)
		}
		out.WriteString("\n")
	}
	if err := os.WriteFile(stem+".akx", ext, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(stem+".evals", []byte(out.String()), 0o644); err != nil {
		t.Fatal(err)
	}
}

// threadTests are the C tests that run threads of their own (the
// allocator's blocks freed across threads, workers, std/http's server,
// std/net, Argon2's lanes, the profiler's sampler), which TestCThreads
// runs again under ThreadSanitizer.
var threadTests = []string{"alloc", "worker", "httpserver", "net", "tls", "password", "prof"}

// TestCThreads builds the core and each of threadTests under
// ThreadSanitizer (which ASan excludes) and runs them: the workers'
// threads and the main thread share nothing but what they hand over.
func TestCThreads(t *testing.T) {
	t.Parallel()
	if runtime.GOOS == "windows" {
		t.Skip("ThreadSanitizer: not with this toolchain on Windows")
	}
	cc, err := cbuild.Find()
	if err != nil {
		t.Skip(err)
	}
	root, _ := filepath.Abs(".")
	srcs, err := cbuild.Sources(root, true)
	if err != nil {
		t.Fatal(err)
	}
	flags := append(append(append([]string{}, cbuild.Flags...), cbuild.Includes(root)...), "-g", "-O1", "-fno-omit-frame-pointer", "-DAK_TEST=1", "-fsanitize=thread")
	tmp := t.TempDir()
	core, err := cc.CompileCached(srcs, flags)
	if err != nil {
		t.Fatal(err)
	}
	objs := cbuild.Paths(core)
	modules := compileModules(t, tmp)
	for _, name := range threadTests {
		t.Run(strings.ToUpper(name[:1])+name[1:], func(t *testing.T) {
			t.Parallel()
			test, err := cc.CompileCached([]string{filepath.Join(root, "test", name+"_test.c")}, flags)
			if err != nil {
				t.Fatal(err)
			}
			obj := cbuild.Paths(test)
			exe := filepath.Join(tmp, name+"_test")
			if err := cc.Link(append(obj, objs...), exe, []string{"-lm", "-fsanitize=thread"}); err != nil {
				t.Fatal(err)
			}
			cmd := exec.Command(exe)
			cmd.Dir = filepath.Join(root, "test")
			cmd.Env = append(os.Environ(), "ASUKA_ROOT="+filepath.Dir(root), "AK_TEST_MODULES="+modules, "TSAN_OPTIONS=halt_on_error=1 second_deadlock_stack=1")
			if testing.Verbose() {
				cmd.Env = append(cmd.Env, "T_VERBOSE=1")
			}
			out, err := cmd.CombinedOutput()
			if err != nil || testing.Verbose() {
				t.Logf("%s", out)
			}
			if err != nil {
				t.Fatal(err)
			}
		})
	}
}

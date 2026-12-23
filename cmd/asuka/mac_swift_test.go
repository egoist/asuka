package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"github.com/egoist/asuka/internal/cbuild"
	"github.com/egoist/asuka/lang/bytecode"
	"github.com/egoist/asuka/lang/target"
)

// needMacBuild skips a test that builds a Mac app where it can't: not on
// a Mac, without Xcode's tools, or with -short.
func needMacBuild(t *testing.T) {
	t.Helper()
	if runtime.GOOS != "darwin" {
		t.Skip("a Mac app builds on a Mac")
	}
	if testing.Short() {
		t.Skip("builds an app (not -short)")
	}
	if _, err := exec.LookPath("xcrun"); err != nil {
		t.Skip("no Xcode command line tools")
	}
	if _, err := cbuild.ForTarget(cbuild.Target{OS: "darwin", Arch: runtime.GOARCH}); err != nil {
		t.Skip(err)
	}
}

// An app's native packages' Swift (testdata/nativeapp's: the pantry,
// internal/nativegen's testdata) is built with the host's Swift into the
// app's executable, linked with the core, with Swift's concurrency runtime
// in its Frameworks for macOS 11 when it links it. An app without native
// packages links the host's module every app shares, compiled once.
func TestMacSwift(t *testing.T) {
	needMacBuild(t)
	if _, err := exec.LookPath("xcodebuild"); err != nil {
		t.Skip("no Xcode")
	}
	app := testNativeApp(t)
	tmp := t.TempDir()
	bundle := filepath.Join(tmp, "App.app")
	exe := filepath.Join(bundle, "Contents", "MacOS", "App")
	b := &macBuild{app: app, work: filepath.Join(tmp, "work"), run: macRunner(false)}
	if err := b.executable(exe, runtime.GOARCH, nil); err != nil {
		t.Fatal(err)
	}
	if err := b.embed(bundle, exe); err != nil {
		t.Fatal(err)
	}
	out, err := exec.Command("nm", exe).Output()
	if err != nil {
		t.Fatal(err)
	}
	s := string(out)
	for _, sym := range []string{"_asuka_start", "_asuka_dev_connect"} {
		if !containsField(s, sym) {
			t.Errorf("the executable hasn't the core's %s", sym)
		}
	}
	if !strings.Contains(s, "AsukaModule_pantry") {
		t.Error("the executable hasn't the pantry's Swift")
	}
	fw := filepath.Join(bundle, "Contents", "Frameworks")
	if macImports(exe, "@rpath/libswift_Concurrency.dylib") {
		if _, err := os.Stat(filepath.Join(fw, "libswift_Concurrency.dylib")); err != nil {
			t.Error("the executable links Swift concurrency, and its runtime isn't in Frameworks")
		}
	}

	// An app without native packages: the host's module from the build
	// cache (or a release's prebuilt one), linked whole, compiled once.
	plainDir := t.TempDir()
	os.WriteFile(filepath.Join(plainDir, "app.asuka"), []byte("app { Text(\"plain\") }\n"), 0o644)
	plain := projectApp(t, plainDir, nil)
	pb := &macBuild{app: plain, work: filepath.Join(tmp, "plain"), run: macRunner(false)}
	objs, pkgs, err := pb.host(runtime.GOARCH, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(objs) != 0 || pkgs == nil || len(pkgs.forceLoad) != 1 || filepath.Base(pkgs.forceLoad[0]) != "libAsuka.a" {
		t.Fatalf("an app without native packages: %v, %+v", objs, pkgs)
	}
	_, again, err := pb.host(runtime.GOARCH, nil)
	if err != nil || again.forceLoad[0] != pkgs.forceLoad[0] {
		t.Errorf("compiled again: %+v %v", again, err)
	}
}

// A Mac app links what its C needs (asuka.toml's [c]): the system's
// libraries and frameworks, and a vendor's static library ([c.prebuilt]),
// in asuka dev's player and in a release.
func TestMacCLibraries(t *testing.T) {
	needMacBuild(t)
	dir := t.TempDir()
	for p, s := range map[string]string{
		"answer.c": "int vendor_answer(void) { return 42; }\n",
		"asuka.toml": `name = "vendored"
id = "dev.asuka.vendored"

[c.macos]
libraries = ["z"]
frameworks = ["OpenCL"]

[c.prebuilt]
macos = "libanswer.a"
`,
		"app.asuka": `extern fn vendor_answer() -> Int32
extern fn zlibVersion() -> CString
extern fn clGetPlatformIDs(n: UInt32, ids: Pointer?, count: Pointer?) -> Int32

app { Text("{vendor_answer()} {zlibVersion()} {clGetPlatformIDs(0, none, none)}") }
`,
	} {
		if err := os.WriteFile(filepath.Join(dir, p), []byte(s), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	for _, args := range [][]string{
		{"clang", "-target", macSwiftArch(runtime.GOARCH) + "-apple-macos" + macMin, "-c", "answer.c", "-o", "answer.o"},
		{"ar", "rcs", "libanswer.a", "answer.o"},
	} {
		cmd := exec.Command("xcrun", args...)
		cmd.Dir = dir
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("%v: %v\n%s", args, err, out)
		}
	}
	app := projectApp(t, dir, nil)
	m, err := app.compile(target.MacOS)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []struct {
		name string
		m    *bytecode.Module // nil: the player's
	}{{"player", nil}, {"release", m}} {
		tmp := t.TempDir()
		exe := filepath.Join(tmp, "App")
		b := &macBuild{app: app, work: filepath.Join(tmp, "work"), release: c.m != nil, run: macRunner(false)}
		if err := b.executable(exe, runtime.GOARCH, c.m); err != nil {
			t.Errorf("%s: %v", c.name, err)
			continue
		}
		for _, lib := range []string{"/usr/lib/libz.1.dylib", "/System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL"} {
			if !macImports(exe, lib) {
				t.Errorf("%s: the executable doesn't link %s", c.name, lib)
			}
		}
	}
}

func containsField(s, f string) bool {
	for _, line := range strings.Split(s, "\n") {
		if fs := strings.Fields(line); len(fs) > 0 && fs[len(fs)-1] == f {
			return true
		}
	}
	return false
}

// The stubs asuka platform generate writes compile: a package with the
// pantry's declarations (every kind of type, interface and view the
// generator writes) and no projects gets them, and a Mac app is built
// with its Swift; its C is checked against its header, its JavaScript
// parsed.
func TestPlatformStubsCompile(t *testing.T) {
	needMacBuild(t)
	if _, err := exec.LookPath("xcodebuild"); err != nil {
		t.Skip("no Xcode")
	}
	src, _ := filepath.Abs(filepath.Join("..", "..", "internal", "nativegen", "testdata", "pantry"))
	pkg := filepath.Join(t.TempDir(), "pantry")
	os.MkdirAll(pkg, 0o755)
	for _, f := range []string{"asuka.toml", "pantry.asuka"} {
		b, err := os.ReadFile(filepath.Join(src, f))
		if err != nil {
			t.Fatal(err)
		}
		os.WriteFile(filepath.Join(pkg, f), b, 0o644)
	}
	if err := cmdPlatform([]string{"generate", pkg}); err != nil {
		t.Fatal(err)
	}
	app := projectApp(t, filepath.Join("testdata", "nativeapp"), map[string]string{"pantry": pkg})
	tmp := t.TempDir()
	b := &macBuild{app: app, work: filepath.Join(tmp, "work"), run: macRunner(false)}
	if err := b.executable(filepath.Join(tmp, "App"), runtime.GOARCH, nil); err != nil {
		t.Fatalf("the stubs' Swift: %v", err)
	}
	core, _ := filepath.Abs(filepath.Join("..", "..", "core"))
	desktop, _ := filepath.Abs(filepath.Join("..", "..", "platform", "desktop", "include"))
	cc := exec.Command("cc", "-std=c17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-fsyntax-only",
		"-I"+filepath.Join(core, "include"), "-I"+desktop, filepath.Join(pkg, "desktop", "pantry.c"))
	if out, err := cc.CombinedOutput(); err != nil {
		t.Errorf("the stubs' C: %v\n%s", err, out)
	}
	if _, err := exec.LookPath("node"); err == nil {
		if out, err := exec.Command("node", "--check", filepath.Join(pkg, "web", "pantry.js")).CombinedOutput(); err != nil {
			t.Errorf("the stubs' JavaScript: %v\n%s", err, out)
		}
	}
}

package main

import (
	"archive/zip"
	"errors"
	"fmt"
	"html"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"sort"
	"strconv"
	"strings"

	"github.com/egoist/asuka/internal/appbuild"
	"github.com/egoist/asuka/internal/cbuild"
	"github.com/egoist/asuka/internal/distpkg"
	iupdate "github.com/egoist/asuka/internal/update"
)

type buildOptions struct {
	platform     string
	sign         string // macOS: a signing identity (default: ad hoc)
	notarize     string // macOS: notarytool's keychain profile ("env": ASUKA_APPLE_ID...)
	simulator    bool   // iOS: a release build for the simulator, unsigned
	distribution string // iOS: app-store, ad-hoc, development
	profile      string // iOS and macOS: a provisioning profile (path, name or UUID)
	appStore     bool   // macOS: a .pkg for the Mac App Store
	out          string
	xcframework  bool     // iOS: an .xcframework to embed in another app
	aar          bool     // Android: an .aar to embed in another app
	apk          bool     // Android: a release .apk to install directly
	abis         []string // Android, Wear OS, with --apk: the ABIs to build (--abi)
	update       bool     // iOS and Android: an over-the-air update of the app's code, not a build
	arch         string   // the Mac, Linux and Windows: amd64 or arm64
	packages     []string // the Mac, Windows, Linux: the packages to make (--package)
	verbose      bool
	version      string // asuka.toml's version, for this build
	publishing   bool   // asuka publish: the update files are required
	base         string // web: the path the site is served at (asuka.toml's web.base)
	bin          string // a program of asuka.toml's [bin.<name>]
	target       string // a program's os-arch

	// dev, for iOS: asuka dev on a device (ios_device.go).
	dev *iosDevBuild
}

func buildFlags(o *buildOptions) *flagSet {
	fs := newFlagSet("build", "[dir]")
	fs.about = "Makes a release build of the app, in dist in its directory; of a program\n" +
		"(fn main, or --bin), an executable for this computer (or --target's)."
	fs.String(&o.bin, "bin", 0, "", "build the `program` asuka.toml's [bin.<name>] names, instead of the app")
	buildTargetFlag(fs, o,
		"the `target` to build for: ios, an .ipa for the App Store (or --distribution); tvos, an Apple TV's .ipa in dist/tvos (--simulator: an .app for its simulator); watchos, an Apple Watch app's .ipa in dist/watchos, a watch-only app (--simulator: an .app for its simulator); android, an .aab for Google Play (a TV's too with asuka.toml's tv.android); wearos, a Wear OS app's .aab in dist/wearos, a standalone watch app (--apk: an .apk); mac, an .app, its .zip and a .dmg in dist/darwin-<arch> (Apple silicon's; --arch amd64: Intel's); windows, a folder in dist/windows-<arch> with the .exe (its icon and version built in) and its assets, its .zip and an installer (a per-user setup .exe), with --package msi an .msi (per machine, for msiexec and IT's deployments), with --package msix an .msix; linux, a folder in dist/linux-<arch> laid out to install (the executable, its desktop file, icons, metainfo and assets), a .tar.gz of it, a .deb, an .rpm, an AppImage, a Flatpak manifest and, with flatpak-builder, its .flatpak bundle; web, a static site (the core and the app as WebAssembly, and the web host) in dist/web; or a desktop's `os-arch`, darwin-arm64, darwin-amd64, linux-amd64, linux-arm64, windows-amd64 or windows-arm64: a program's executable for it (another computer's needs Zig), an app's mac, linux or windows build for that arch. Default: this computer's")
	fs.String(&o.sign, "sign", 0, "", "macOS: a signing `identity`, e.g. \"Developer ID Application: ...\" (default: ad hoc)")
	fs.String(&o.notarize, "notarize", 0, "", "macOS: notarize the signed app and staple the ticket: a notarytool keychain `profile` (xcrun notarytool store-credentials), or \"env\" for ASUKA_APPLE_ID, ASUKA_APPLE_PASSWORD (app-specific) and ASUKA_TEAM_ID")
	fs.Bool(&o.simulator, "simulator", 0, "iOS, tvOS, watchOS: a release .app for the simulator instead (not signed for devices)")
	fs.Bool(&o.xcframework, "xcframework", 0, "iOS: AsukaApp.xcframework, the app to embed in an app made in Xcode (import AsukaApp; AsukaViewController())")
	fs.String(&o.base, "base", 0, "", "web: the `path` the site is served at, \"/app/\" for https://example.com/app/ (default: asuka.toml's web.base, else \"/\")")
	fs.String(&o.arch, "arch", 0, "", "the Mac: arm64 or amd64 (Intel; default: arm64); Linux: amd64 or arm64 (default: this machine's, else amd64); Windows: amd64 or arm64 (default: amd64, which runs on Windows on Arm too)")
	packageFlag(fs, &o.packages)
	fs.Bool(&o.apk, "apk", 0, "Android, Wear OS: a signed release .apk with every ABI (or --abi's), to install with adb install (testing, sideloading, an emulator), instead of the .aab for Google Play")
	abiFlag(fs, &o.abis)
	fs.Bool(&o.update, "update", 0, "iOS, tvOS, watchOS, Android, Wear OS: an over-the-air update of the app's code instead of a build, in dist/updates (tvOS's in dist/tvos/updates, watchOS's in dist/watchos/updates, Wear OS's in dist/wearos/updates): its module, signed, and its manifest, for the platform's builds whose native side it fits (asuka.toml's updates)")
	fs.Bool(&o.aar, "aar", 0, "Android: an .aar, the app to embed in an app made in Android Studio (start dev.asuka.AsukaActivity)")
	fs.String(&o.distribution, "distribution", 0, "app-store", "iOS: app-store, ad-hoc or development")
	fs.String(&o.profile, "profile", 0, "", "iOS and macOS: a provisioning `profile`'s path, name or UUID (default: asuka.toml's (macOS: or ASUKA_MAC_PROFILE), else the best match installed; macOS: only for an app whose packages need one: push, Sign in with Apple, App Attest)")
	fs.Bool(&o.appStore, "appstore", 0, "macOS: a .pkg for the Mac App Store: the app sandboxed, signed with a Mac App Store profile's certificate (Apple Distribution), the .pkg with Mac Installer Distribution")
	fs.String(&o.out, "out", 'o', "", "the output `directory` (default: dist in the app's directory)")
	fs.String(&o.version, "version", 0, "", "the `version` to build, in place of asuka.toml's (as CI takes it from the tag: 1.2.0, 1.3.0-beta.1)")
	fs.Bool(&o.verbose, "verbose", 'v', "print the commands asuka runs")
	variantFlags(fs)
	return fs
}

// buildTargetFlag is build's --target: an app's target (ios, mac...),
// or a desktop's os-arch (linux-arm64), for a program or an app.
func buildTargetFlag(fs *flagSet, o *buildOptions, usage string) {
	names := []string{platformIOS, platformAndroid, platformMac, platformWindows, platformLinux, platformWeb, platformTVOS, platformWatchOS, platformWearOS}
	fs.Func("target", 't', usage, func(s string) error {
		switch {
		case slices.Contains(names, s):
			o.platform = s
		case slices.Contains(programTargets, s):
			o.target = s
		default:
			return fmt.Errorf("--target %s: one of %s, or a desktop's os-arch: %s", s, strings.Join(names, ", "), strings.Join(programTargets, ", "))
		}
		return nil
	})
}

// desktopOS is a desktop target's os, as an os-arch names it (mac:
// darwin), and back.
var desktopOS = map[string]string{platformMac: "darwin", platformLinux: "linux", platformWindows: "windows"}

// packageFlag is --package: the packages a desktop build makes,
// comma separated or the flag given again.
func packageFlag(fs *flagSet, p *[]string) {
	fs.Func("package", 0, "the Mac: the `packages` to make of zip and dmg; Windows: of zip, installer (a per-user setup .exe), msi (a per-machine Windows Installer package) and msix; Linux: of tar.gz, deb, rpm, appimage and flatpak (its manifest, and its bundle where flatpak-builder is); comma separated (default: asuka.toml's mac.packages, windows.packages or linux.packages, else all but Windows' msi and msix)", func(s string) error {
		for _, x := range strings.Split(s, ",") {
			if x = strings.TrimSpace(x); x != "" {
				*p = append(*p, x)
			}
		}
		return nil
	})
}

// abiFlag is --abi: the Android ABIs an --apk build carries, comma
// separated or the flag given again.
func abiFlag(fs *flagSet, p *[]string) {
	fs.Func("abi", 0, "Android, Wear OS, with --apk: the `abis` to build of arm64-v8a, armeabi-v7a and x86_64, comma separated (default: all)", func(s string) error {
		added := false
		for _, x := range strings.Split(s, ",") {
			if x = strings.TrimSpace(x); x != "" {
				if !slices.ContainsFunc(androidABIs, func(a androidABI) bool { return a.abi == x }) {
					return fmt.Errorf("%q isn't an Android ABI (%s)", x, strings.Join(androidABINames(), ", "))
				}
				*p = append(*p, x)
				added = true
			}
		}
		if !added {
			return fmt.Errorf("one of %s", strings.Join(androidABINames(), ", "))
		}
		return nil
	})
}

// setVersion makes --version the app's version for the build.
func (o *buildOptions) setVersion(app *asukaApp) error {
	if o.version == "" {
		return nil
	}
	v := strings.TrimPrefix(o.version, "v")
	if !iupdate.ValidVersion(v) {
		return fmt.Errorf("--version %q isn't a version (1.2.0, 1.3.0-beta.1)", o.version)
	}
	app.cfg.Version = v
	return nil
}

// absOut makes --out absolute: the tools a build runs (codesign, ditto)
// don't all work in the directory asuka does.
func (o *buildOptions) absOut() error {
	if o.out == "" {
		return nil
	}
	var err error
	o.out, err = filepath.Abs(o.out)
	return err
}

func cmdBuild(args []string) error {
	var o buildOptions
	fs := buildFlags(&o)
	if err := fs.parse(args); err != nil {
		return err
	}
	if err := o.absOut(); err != nil {
		return err
	}
	appbuild.Debug = false // a release: @debug is false
	if err := useVariant(); err != nil {
		return err
	}
	dir := "."
	if fs.Arg(0) != "" {
		dir = fs.Arg(0)
	}
	program := o.bin != "" || isProgramDir(dir)
	if o.target != "" && !program {
		// An app's desktop build for an os-arch: its target and --arch.
		goos, arch, _ := strings.Cut(o.target, "-")
		for p, g := range desktopOS {
			if g == goos {
				o.platform = p
			}
		}
		if o.arch != "" && o.arch != arch {
			return fmt.Errorf("--target %s and --arch %s: one arch", o.target, o.arch)
		}
		o.arch, o.target = arch, ""
	}
	if program && (o.platform == "" || desktopPlatform(o.platform)) || o.target != "" {
		if len(o.abis) > 0 {
			return errors.New("--abi is for --target android or wearos with --apk")
		}
		proj, err := appbuild.Load(dir)
		if err != nil {
			return err
		}
		cbuild.SetProject(proj.Dir)
		setSourceDateEpoch(proj.Dir)
		if o.bin != "" {
			if proj, err = proj.Bin(o.bin); err != nil {
				return err
			}
		}
		return cmdBuildProgram(proj, &o)
	}
	if o.platform == "" {
		if o.platform = thisComputer(); o.platform == "" {
			return errors.New("usage: asuka build --target ios|android|mac|windows|linux|web [flags] [dir]")
		}
	}
	if len(o.packages) > 0 && !desktopPlatform(o.platform) {
		return errors.New("--package is for --target mac, windows or linux")
	}
	if len(o.abis) > 0 {
		if o.platform != platformAndroid && o.platform != platformWearOS {
			return errors.New("--abi is for --target android or wearos with --apk")
		}
		if !o.apk || o.aar || o.update {
			return errors.New("--abi goes with --apk")
		}
	}
	app, err := loadRelease(dir, o.platform)
	if err != nil {
		return err
	}
	if err := o.setVersion(app); err != nil {
		return err
	}
	if o.out == "" {
		o.out = variantOut(filepath.Join(app.dir, "dist"))
		if ownDist(o.platform) {
			o.out = filepath.Join(o.out, o.platform) // beside iOS's .ipa or Android's .aab, of the same name
		}
	}
	if err := os.MkdirAll(o.out, 0o755); err != nil {
		return err
	}
	if (o.platform == platformTVOS || o.platform == platformWatchOS) && o.xcframework {
		return fmt.Errorf("--xcframework is iOS's: a %s build is an app", o.platform)
	}
	if o.update {
		if !otaPlatform(o.platform) {
			return errors.New("--update is iOS's, tvOS's, watchOS's, Android's and Wear OS's: a desktop build writes its update itself")
		}
		_, _, err := writeOTAUpdate(app, o.platform, o.out)
		return err
	}
	switch o.platform {
	case platformIOS:
		if o.xcframework {
			return buildIOSFramework(app, &o)
		}
		return buildIOS(app, &o)
	case platformTVOS:
		return buildIOS(app, &o) // tvOS's SDK (buildIOS)
	case platformWatchOS:
		return buildWatch(app, &o)
	case platformWearOS:
		return buildWearOS(app, &o)
	case platformMac:
		return buildMac(app, &o)
	case platformWindows:
		return buildWindows(app, &o)
	case platformLinux:
		return buildLinux(app, &o)
	case platformWeb:
		return buildWeb(app, &o)
	}
	if o.aar {
		return buildAndroidAAR(app, &o)
	}
	return buildAndroid(app, &o)
}

// ownDist reports whether platform's builds go in a folder of their own in
// dist: an Apple TV's and a watch's, whose files are named as the phone's.
func ownDist(platform string) bool {
	return platform == platformTVOS || platform == platformWatchOS || platform == platformWearOS
}

// plist writes an XML property list of strings, bools, integers, reals,
// arrays and nested dicts.
func plist(m map[string]any) string {
	var b strings.Builder
	b.WriteString(`<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
`)
	writePlist(&b, m, 0)
	b.WriteString("</plist>\n")
	return b.String()
}

func writePlist(b *strings.Builder, v any, depth int) {
	ind := strings.Repeat("\t", depth)
	switch x := v.(type) {
	case map[string]any:
		b.WriteString(ind + "<dict>\n")
		keys := make([]string, 0, len(x))
		for k := range x {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		for _, k := range keys {
			fmt.Fprintf(b, "%s\t<key>%s</key>\n", ind, html.EscapeString(k))
			writePlist(b, x[k], depth+1)
		}
		b.WriteString(ind + "</dict>\n")
	case []string:
		b.WriteString(ind + "<array>\n")
		for _, s := range x {
			fmt.Fprintf(b, "%s\t<string>%s</string>\n", ind, html.EscapeString(s))
		}
		b.WriteString(ind + "</array>\n")
	case []any:
		b.WriteString(ind + "<array>\n")
		for _, e := range x {
			writePlist(b, e, depth+1)
		}
		b.WriteString(ind + "</array>\n")
	case []int:
		b.WriteString(ind + "<array>\n")
		for _, n := range x {
			fmt.Fprintf(b, "%s\t<integer>%d</integer>\n", ind, n)
		}
		b.WriteString(ind + "</array>\n")
	case bool:
		if x {
			b.WriteString(ind + "<true/>\n")
		} else {
			b.WriteString(ind + "<false/>\n")
		}
	case int:
		fmt.Fprintf(b, "%s<integer>%d</integer>\n", ind, x)
	case int64:
		fmt.Fprintf(b, "%s<integer>%d</integer>\n", ind, x)
	case float64:
		fmt.Fprintf(b, "%s<real>%s</real>\n", ind, strconv.FormatFloat(x, 'g', -1, 64))
	case plistDict:
		writePlist(b, map[string]any(x), depth)
	default:
		fmt.Fprintf(b, "%s<string>%s</string>\n", ind, html.EscapeString(fmt.Sprint(x)))
	}
}

// desktopDir is where a desktop build for platform (darwin, windows,
// linux: as its updates' target names it) and arch goes: a directory of its own in the output, so that another
// architecture's build beside it (Apple silicon's and Intel's) doesn't
// write over it.
func desktopDir(o *buildOptions, platform, arch string) string {
	return filepath.Join(o.out, platform+"-"+arch)
}

// releaseFile is the path of a desktop build's file to hand out, in its
// directory: named for the app, its version, the platform and the
// architecture (notes-1.2.0-darwin-arm64.zip), as its update files are, so
// that every build's can go in one flat list (a GitHub release's).
func releaseFile(app *asukaApp, o *buildOptions, platform, arch, ext string) string {
	name := exeSlug(app.displayName(), app.bundleID) + "-" + app.cfg.Version + "-" + platform + "-" + arch + ext
	return filepath.Join(desktopDir(o, platform, arch), name)
}

// zipDir writes a .zip of dir at out, its entries under dir's name (a
// Windows build's folder, unzipped as it was).
func zipDir(dir, out string) error {
	tmp := out + ".tmp"
	f, err := os.Create(tmp)
	if err != nil {
		return err
	}
	zw := zip.NewWriter(f)
	base := filepath.Dir(dir)
	err = filepath.WalkDir(dir, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(base, p)
		if err != nil {
			return err
		}
		info, err := d.Info()
		if err != nil {
			return err
		}
		h, err := zip.FileInfoHeader(info)
		if err != nil {
			return err
		}
		h.Name = filepath.ToSlash(rel)
		h.Modified = distpkg.Epoch() // the sources', not when the build ran (repro.go)
		if d.IsDir() {
			h.Name += "/"
			_, err = zw.CreateHeader(h)
			return err
		}
		h.Method = zip.Deflate
		w, err := zw.CreateHeader(h)
		if err != nil {
			return err
		}
		src, err := os.Open(p)
		if err != nil {
			return err
		}
		defer src.Close()
		_, err = io.Copy(w, src)
		return err
	})
	if cerr := zw.Close(); err == nil {
		err = cerr
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		os.Remove(tmp)
		return err
	}
	return os.Rename(tmp, out)
}

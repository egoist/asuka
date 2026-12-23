//go:build e2e

package e2e

import (
	"runtime"
	"strconv"
	"testing"
)

// TestSelectAllWeb presses select all (Cmd+A on a Mac, Ctrl+A elsewhere)
// in headless Chrome (e2e/testdata/select-all): it selects the selectable
// text last pressed, and leaves a field, and a screen or a sheet over that
// text, to the browser.
func TestSelectAllWeb(t *testing.T) {
	browser := chrome()
	if browser == "" {
		t.Skip("no Chrome (ASUKA_CHROME)")
	}
	d := devtoolsPage(t, browser, webServer(t, "e2e/testdata/select-all"), "1")
	waitText(t, d, "AK-2041-7785")
	key := func(p map[string]any) {
		t.Helper()
		for _, typ := range []string{"keyDown", "keyUp"} {
			p["type"] = typ
			var r struct{}
			if err := d.call("Input.dispatchKeyEvent", p, &r); err != nil {
				t.Fatal(err)
			}
			delete(p, "commands")
		}
	}
	selectAll := func(what, js, want string) {
		t.Helper()
		mods := 2 // Ctrl
		if runtime.GOOS == "darwin" {
			mods = 4 // Meta
		}
		// commands: what the shortcut does in a browser, unless the page takes the key.
		key(map[string]any{"key": "a", "code": "KeyA", "windowsVirtualKeyCode": 65, "modifiers": mods, "commands": []string{"selectAll"}})
		var got string
		if err := pageEval(d, js, &got); err != nil {
			t.Fatal(err)
		}
		if got != want {
			t.Errorf("select all %s selects %q, want %q", what, got, want)
		}
	}
	focus := func(find string) {
		t.Helper()
		var ok bool
		if err := pageEval(d, `(() => { const e = `+find+`; e?.focus(); return !!e; })()`, &ok); err != nil || !ok {
			t.Fatalf("no %s: %v", find, err)
		}
	}
	// enter presses a button from the keyboard: the text last pressed stays.
	enter := func(label, shows string) {
		t.Helper()
		focus(`[...document.querySelectorAll("button")].find((b) => b.textContent === ` + strconv.Quote(label) + `)`)
		key(map[string]any{"key": "Enter", "code": "Enter", "windowsVirtualKeyCode": 13, "text": "\r"})
		waitText(t, d, shows)
		settle(t, d)
	}
	const selection = `getSelection().toString()`
	pressText(t, d, "AK-2041-7785")
	selectAll("in the first text", selection, "AK-2041-7785")
	pressText(t, d, "AK-2041-7785")
	selectAll("in it again", selection, "AK-2041-7785")
	pressText(t, d, "12 Harbor Street")
	selectAll("in the second text", selection, "12 Harbor Street")
	focus(`document.querySelector("input")`)
	selectAll("in the field", `(() => { const f = document.activeElement; return f.value.slice(f.selectionStart, f.selectionEnd); })()`, "Ada")
	enter("Open", "In the sheet")
	selectAll("in a sheet over it", selection, "In the sheet")
	key(map[string]any{"key": "Escape", "code": "Escape", "windowsVirtualKeyCode": 27})
	settle(t, d)
	enter("Push", "In the screen")
	selectAll("in a screen over it", selection, "In the screen")
}

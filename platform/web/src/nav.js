// Navigation in a browser:
//
//   - A Stack shows its top Screen under a header bar of its own (as the
//     Windows host's): a back button while there's a screen to go back
//     to, the screen's title, its bar buttons, its search field. Pushes
//     and pops slide (they cross-fade with reduced motion); a screen with
//     zoomFrom grows out of the view on the screen below that shares its
//     key, and goes back into it.
//   - A screen's Toolbar is a bar at the bottom of its stack, under the
//     screens (the buttons that don't fit in a More options menu), and its
//     Primary action a floating button at the bottom trailing corner, over
//     the screen and the bar; an extended one with its title, which folds
//     to its icon as the screen's content scrolls down.
//   - Tabs are a bar of tabs at the bottom, the selected page above it.
//   - A Sheet is a modal <dialog> (the top layer: what's under it is
//     inert): a bottom sheet on a narrow window, which the user drags
//     between its detents (sheet.js), a centered card on a wide one, as
//     tall as the detent it's at. Escape, a click outside or a swipe down
//     dismisses it (NoDismiss: Escape alone). One with Undimmed is a
//     non-modal <dialog> (show()): at that detent or lower what's behind
//     it is neither dimmed nor inert, and above it a backdrop of its own
//     fades in and the page goes inert, as Apple Maps' sheet. A
//     FullScreen one covers the whole page (a Window's panel's content,
//     for one declared in a Window), sliding up; only Escape (or going
//     back) dismisses it.
//   - An Alert is a modal <dialog> too; an action sheet's buttons a list.
//   - A Popover is a popover element next to what it points at.
//   - A SplitView is a sidebar beside its detail Stack; on a narrow
//     window, a drawer the detail's header opens.
//   - A Window is a panel in the page the user can move and resize
//     (window.js: what a WindowHandle does to it, and its options). A
//     flyout and a panel are frameless ones over the others, closed as
//     the user closes them on a press outside them (but in a window of
//     theirs, a modal one over a flyout) and on an Escape their content
//     leaves.
//
// Going back is the browser's: its back button (a history entry stands
// for the app's back while there's somewhere to go back to), Escape,
// Alt+Left (⌘[ on a Mac) and a swipe from the leading edge on touch
// screens: it closes the newest dialog, or pops the innermost stack.
//
// With a Router (history.js), the address bar shows the screen and each
// step of the router's navigation is an entry of the page's history: its
// stacks and sheets (Routed) go back through it, and the entry standing
// for the app's back is kept only for what the router doesn't route (an
// Alert, a Sheet of its own, a Stack outside it).
//
// Screens, sheets, popovers and windows are sized by the host, which
// reports each one's Environment.

import { Kind, KindProp as P, Event, Events, Command, Reader, TitleBar, WindowAction, DetentKind, environment as newEnv } from "./ops.js";
import { Flag, place, center, trayAnchor, focusIn, transient } from "./window.js";
import { own, autocomplete, inputModes } from "./views.js";
import { keyOf } from "./keys.js";
import { decodeAlertFields, fieldChanged, AlertFieldFlags } from "./alertfields.js";
import { decodeActions } from "./host.js";
import { MenuFlags } from "./actions.js";
import { withPicks } from "./menu.js";
import { symbolSVG } from "./media.js";
import { decodeSidebar, sameShape, badgeNumber } from "./sidebar.js";
import * as text from "./text.js";
import { snackbarKind, presentSnackbar, placeSnackbar } from "./snackbar.js";
import { RouteHistory, decodeLocation, encodeLocationEvent } from "./history.js";
import { decodeDetents, resolveHeights, shortest, tallest, fitsOnly, hasFit, settle, dimming, shownHeight } from "./sheet.js";
import "./doubleclick.js"; // a double-click's second press on what its first opened

const headerHeight = 52;
const searchHeight = 48;
const tabBarHeight = 56;
const toolbarHeight = 50;
/** A screen's Toolbar's Action events: toolbarBase + the item's number (ops.ScreenToolbarActions); its Primary's: primaryBase + it. */
export const toolbarBase = 2 ** 32;
export const primaryBase = 2 ** 33;
const sidebarWidth = 280;

function div(cls) {
  const d = document.createElement("div");
  if (cls) d.className = cls;
  return d;
}

function iconButton(symbol, label, rtl) {
  const b = document.createElement("button");
  b.type = "button";
  b.className = "asuka-bar-button asuka-control";
  b.setAttribute("aria-label", label);
  const s = symbolSVG(symbol, rtl);
  if (s) b.appendChild(s);
  return b;
}

/**
 * onBackdropPress calls f for a press on dialog d's backdrop (d itself,
 * around its content): a click there whose press began there too. A tap
 * that opens a dialog as it ends (Press is the pointerup's) is followed in
 * iOS Safari by its click, hit-tested at the finger once the dialog shows:
 * on the backdrop, though the press began on what opened it.
 */
function onBackdropPress(d, f) {
  let down = false;
  d.addEventListener("pointerdown", (e) => { down = e.target === d; });
  d.addEventListener("click", (e) => {
    const pressed = down;
    down = false;
    if (e.target === d && pressed) f();
  });
}

/** onScrimPress runs f on a click on a non-modal sheet's backdrop while it dims (it takes presses only then). */
function onScrimPress(el, f) {
  el.addEventListener("click", (e) => { if (e.target === el && el.classList.contains("asuka-dimming")) f(); });
}

/**
 * draggableFrom reports whether a press at el drags the sheet dialog d
 * it's in, once it moves: not one on a field, nor in a view that
 * scrolls up and down, which takes the drag itself.
 */
function draggableFrom(el, d) {
  for (let x = el; x && x !== d; x = x.parentElement) {
    if (x.matches?.("input, textarea, select, [contenteditable=''], [contenteditable='true']")) return false;
    if (x.scrollHeight > x.clientHeight + 1) {
      const o = getComputedStyle(x).overflowY;
      if (o === "auto" || o === "scroll") return false;
    }
  }
  return true;
}

/** fallbackWords are the host's words where the core has none (in English); a catalog's missing word too. */
const fallbackWords = {
  back: "Back", ok: "OK", search: "Search", increase: "Increase", decrease: "Decrease", moreOptions: "More options", close: "Close",
  remove: "Remove", startDate: "Start date", endDate: "End date",
};

export class Navigation {
  constructor(h) {
    this.h = h;
    this.dialogs = []; // shown sheets, alerts, popovers and windows, oldest first
    this.guard = false; // a history entry stands for the app's back
    this.words = {};
    this.routes = null; // the main window's Router's address (history.js)
    this.pressed = null; // the selectable text the last press was in, and what it said
    this.pressedText = "";
    addEventListener("popstate", (e) => this.popstate(e));
    addEventListener("keydown", (e) => this.key(e));
    addEventListener("pointerdown", (e) => this.pressOutside(e), true);
    addEventListener("pointerdown", (e) => {
      this.pressed = e.target.closest?.(".asuka-selectable");
      this.pressedText = this.pressed?.textContent;
    }, true);
    this.edgeSwipe();
  }

  word(key) {
    const loc = this.h.locale || navigator.language;
    let w = this.words[loc];
    if (!w) {
      try { w = this.words[loc] = JSON.parse(this.h.core.words(loc)); } catch { w = fallbackWords; }
    }
    return w[key] || fallbackWords[key] || key;
  }

  /** badgeWords says a badge for a screen reader, in the app's language: a count as so many items ("3 items"), other text as it is. */
  badgeWords(text) {
    const loc = this.h.locale || navigator.language;
    try { return this.h.core.badge(loc, text); } catch {}
    const n = badgeNumber(text);
    return n === null ? text : `${n} ${n === 1 ? "item" : "items"}`;
  }

  /**
   * showBadge puts a badge in el (a tab, a sidebar row), after its title:
   * its text, shown (the class's look) and hidden from a screen reader,
   * which hears it in el's name instead, a count as so many items
   * ("Inbox, 3 items"); empty, none.
   */
  showBadge(el, title, badge, cls) {
    let b = el.querySelector(":scope > ." + cls);
    if (!badge) {
      b?.remove();
      el.removeAttribute("aria-label");
      return;
    }
    if (!b) {
      b = document.createElement("span");
      b.className = cls;
      b.setAttribute("aria-hidden", "true");
      el.append(b);
    }
    b.textContent = badge;
    el.setAttribute("aria-label", title + ", " + this.badgeWords(badge));
  }

  rootChanged() { this.updateGuard(); }

  directionChanged() {
    for (const n of this.h.nodes.values()) if (n.kind === Kind.Stack && n.stack) this.updateHeader(n);
  }

  /** layout sizes the host-sized views again (the window or a stack resized). */
  layout() {
    for (const n of this.h.nodes.values()) {
      if (n.kind === Kind.Stack || n.kind === Kind.Tabs || n.kind === Kind.Split) this.layoutScreens(n);
      else if ((n.kind === Kind.Sheet || n.kind === Kind.Window) && n.shown) this.sizeDialog(n);
      else if (n.kind === Kind.Alert && n.shown) this.placeOnWindow(n);
      else if (n.kind === Kind.Popover && n.shown) this.placePopover(n);
      else if (n.kind === Kind.Snackbar) placeSnackbar(this.h, n);
    }
  }

  // --- Screens' environments ---

  /** report sends a screen's, sheet's or popover's environment if it changed. */
  report(n, w, h, el, top = 0) {
    if (w <= 0 || h <= 0) return;
    const e = this.h.env();
    e.width = w;
    e.height = h;
    // The safe area it overlaps: the root's insets less how far it is from each edge.
    const c = this.h.container.getBoundingClientRect();
    const r = (el || n.el).getBoundingClientRect();
    // Where it rests: what slides it in or out (a screen pushed or popped,
    // a sheet's dialog, a sheet dragged down) is measured without that
    // translation, so its environment is its place's, not the animation's
    // (a screen pushed from the right would have the whole width as its
    // right inset).
    let x = r.left, y = r.top;
    for (let p = el || n.el; p && p !== this.h.container; p = p.parentElement) {
      const cs = getComputedStyle(p);
      if (cs.transform && cs.transform !== "none") {
        const m = new DOMMatrixReadOnly(cs.transform);
        x -= m.m41;
        y -= m.m42;
      }
      if (cs.translate && cs.translate !== "none") {
        const [tx, ty] = cs.translate.split(" ");
        x -= parseFloat(tx) || 0;
        y -= parseFloat(ty) || 0;
      }
    }
    const dt = y - c.top, dl = x - c.left, db = c.bottom - (y + h), dr = c.right - (x + w);
    e.safeTop = Math.max(0, e.safeTop - dt);
    e.safeLeft = Math.max(0, e.safeLeft - dl);
    e.safeBottom = Math.max(0, e.safeBottom - db);
    e.safeRight = Math.max(0, e.safeRight - dr);
    if (e.keyboard) e.keyboard = Math.max(0, e.keyboard - db);
    e.safeTop = Math.max(e.safeTop, top); // a Window's hidden title bar
    const key = JSON.stringify(e);
    if (n.envKey === key) return;
    n.envKey = key;
    this.h.dispatch(Events.environment(n.id, e));
  }

  layoutScreens(n) {
    if (!n.placed) return;
    const [, , w, h] = n.frame;
    if (n.kind === Kind.Stack) {
      const bar = this.barHeight(n);
      n.stack.bar.style.height = bar + "px";
      n.stack.bar.hidden = bar === 0;
      const foot = this.footHeight(n);
      n.stack.foot.style.height = foot + "px";
      n.stack.foot.hidden = foot === 0;
      for (const s of n.children) this.placeScreen(s, 0, bar, w, h - bar - foot);
      this.fitToolbar(n);
      this.placeFab(n);
    } else if (n.kind === Kind.Tabs) {
      const bar = tabBarHeight + this.h.safeArea()[2] * (this.touchesBottom(n) ? 1 : 0);
      n.tabs.bar.style.height = bar + "px";
      for (const s of n.children) this.placeScreen(s, 0, 0, w, h - bar);
    } else if (n.kind === Kind.Split) {
      this.layoutSplit(n);
    }
  }

  touchesBottom(n) {
    const c = this.h.container.getBoundingClientRect(), r = n.el.getBoundingClientRect();
    return Math.abs(c.bottom - r.bottom) < 1;
  }

  touchesTop(n) {
    const c = this.h.container.getBoundingClientRect(), r = n.el.getBoundingClientRect();
    return Math.abs(r.top - c.top) < 1;
  }

  placeScreen(s, x, y, w, h) {
    if (s.leaving) return;
    const st = s.el.style;
    st.left = x + "px";
    st.top = y + "px";
    st.width = w + "px";
    st.height = Math.max(h, 0) + "px";
    s.frame = [x, y, w, h];
    this.report(s, w, h);
  }

  // --- Stack ---

  barHeight(stack) {
    const top = this.topScreen(stack);
    if (!top) return 0;
    const shown = top.title || top.actions?.length || top.search != null || this.live(stack) > 1 || this.drawerButton(stack);
    if (!shown) return 0;
    const safe = this.touchesTop(stack) ? this.h.safeArea()[0] : 0;
    return headerHeight + safe + (top.search != null && !top.searchButton ? searchHeight : 0);
  }

  live(stack) { return stack.children.filter((s) => !s.leaving).length; }

  // --- A screen's Toolbar and Primary action ---

  /** footHeight is the height of a stack's bottom bar: its top screen's Toolbar, over the safe area at the bottom. */
  footHeight(stack) {
    const top = this.topScreen(stack);
    if (!top?.toolbar?.length) return 0;
    return toolbarHeight + (this.touchesBottom(stack) ? this.h.safeArea()[2] : 0);
  }

  /** actionButton makes a bar's button for an action: its icon (its title is its label), else its title; with children, it opens them as a menu. */
  actionButton(screen, a, base, rtl) {
    const b = a.icon ? iconButton(a.icon, a.title, rtl) : document.createElement("button");
    if (!a.icon) {
      b.type = "button";
      b.className = "asuka-bar-button asuka-bar-text asuka-control";
      b.textContent = a.title;
    }
    b.title = a.title;
    if (a.role === 2) b.classList.add("asuka-destructive");
    if (a.flags & MenuFlags.Disabled) b.disabled = true;
    if (a.flags & MenuFlags.Submenu) {
      b.setAttribute("aria-haspopup", "menu");
      b.addEventListener("click", () => this.h.menus.show(withPicks(a.items, (c) => this.h.emit(screen, Event.Action, (id) => Events.action(id, base + c.index))), 0, 0, b));
    } else {
      b.addEventListener("click", () => this.h.emit(screen, Event.Action, (id) => Events.action(id, base + a.index)));
    }
    return b;
  }

  /** updateFooter shows the top screen's Toolbar in its stack's bottom bar, and its Primary action as the floating button. */
  updateFooter(stack) {
    const s = stack.stack;
    const top = this.topScreen(stack);
    const rtl = getComputedStyle(stack.el).direction === "rtl";
    s.foot.textContent = "";
    s.footItems = [];
    for (const a of top?.toolbar || []) {
      const b = this.actionButton(top, a, toolbarBase, rtl);
      s.footItems.push({ a, b });
      s.foot.appendChild(b);
    }
    const more = iconButton("ellipsis.circle", this.word("moreOptions"), rtl);
    more.setAttribute("aria-haspopup", "menu");
    more.title = this.word("moreOptions");
    more.hidden = true;
    more.addEventListener("click", () => {
      const rest = s.footItems.filter((x) => x.b.hidden).map((x) => x.a);
      this.h.menus.show(withPicks(rest, (c) => this.h.emit(top, Event.Action, (id) => Events.action(id, toolbarBase + c.index))), 0, 0, more);
    });
    s.more = more;
    s.foot.appendChild(more);
    const p = top?.primary;
    const fab = s.fab;
    fab.textContent = "";
    fab.hidden = !p;
    if (p) {
      const sym = p.icon && symbolSVG(p.icon, rtl);
      if (sym) fab.appendChild(sym);
      if (!sym || top.primaryExtended) {
        const label = document.createElement("span");
        label.textContent = p.title;
        fab.appendChild(label);
      }
      fab.setAttribute("aria-label", p.title);
      fab.title = p.title;
      fab.disabled = !!(p.flags & MenuFlags.Disabled);
      fab.classList.toggle("asuka-fab-extended", !sym || !!top.primaryExtended);
      fab.classList.toggle("asuka-destructive", p.role === 2);
      if (p.flags & MenuFlags.Submenu) fab.setAttribute("aria-haspopup", "menu"); else fab.removeAttribute("aria-haspopup");
      fab.onclick = () => {
        if (p.flags & MenuFlags.Submenu) this.h.menus.show(withPicks(p.items, (c) => this.h.emit(top, Event.Action, (id) => Events.action(id, primaryBase + c.index))), 0, 0, fab);
        else this.h.emit(top, Event.Action, (id) => Events.action(id, primaryBase));
      };
    }
    s.fabFolded = false;
    fab.classList.remove("asuka-fab-folded");
  }

  /** fitToolbar puts the buttons that don't fit in the bottom bar in its More options menu. */
  fitToolbar(stack) {
    const s = stack.stack;
    if (!s.footItems?.length || s.foot.hidden) return;
    for (const x of s.footItems) x.b.hidden = false;
    s.more.hidden = true;
    const over = () => s.foot.scrollWidth > s.foot.clientWidth + 0.5;
    if (!over()) return;
    s.more.hidden = false;
    for (let i = s.footItems.length - 1; i >= 0 && over(); i--) s.footItems[i].b.hidden = true;
  }

  /** placeFab puts the floating button over the bottom trailing corner: above the bar, or the safe area. */
  placeFab(stack) {
    const s = stack.stack;
    if (s.fab.hidden) return;
    const foot = this.footHeight(stack);
    const safe = this.h.safeArea();
    const rtl = getComputedStyle(stack.el).direction === "rtl";
    const side = 16 + (rtl ? safe[3] : safe[1]);
    s.fab.style.bottom = (foot ? foot + 16 : 16 + (this.touchesBottom(stack) ? safe[2] : 0)) + "px";
    s.fab.style.left = rtl ? side + "px" : "";
    s.fab.style.right = rtl ? "" : side + "px";
  }

  /** scrolled folds an extended floating button to its icon as the top screen's content scrolls down, and unfolds it scrolling up. */
  scrolled(stack, e) {
    const s = stack.stack;
    const top = this.topScreen(stack);
    const t = e.target;
    if (!top?.primaryExtended || s.fab.hidden || !(t instanceof Element) || !top.el.contains(t) || !s.fab.querySelector("svg")) return;
    const y = t.scrollTop, last = s.scrollY.get(t) ?? 0;
    s.scrollY.set(t, y);
    const fold = y > 0 && y > last;
    if (y <= 0 || fold !== s.fabFolded && Math.abs(y - last) > 2) {
      s.fabFolded = fold && y > 0;
      s.fab.classList.toggle("asuka-fab-folded", s.fabFolded);
    }
  }

  topScreen(stack) {
    for (let i = stack.children.length - 1; i >= 0; i--) if (!stack.children[i].leaving) return stack.children[i];
    return null;
  }

  updateHeader(stack) {
    const s = stack.stack;
    const top = this.topScreen(stack);
    const bar = s.bar;
    const rtl = getComputedStyle(stack.el).direction === "rtl";
    bar.style.paddingTop = (this.touchesTop(stack) ? this.h.safeArea()[0] : 0) + "px";
    s.leading.textContent = "";
    s.trailing.textContent = "";
    s.title.textContent = top?.title || "";
    if (top && this.live(stack) > 1) {
      const b = iconButton("chevron.backward", this.word("back"), rtl);
      b.classList.add("asuka-back");
      b.addEventListener("click", () => this.goBack(stack));
      s.leading.appendChild(b);
    } else if (this.drawerButton(stack)) {
      const b = iconButton("sidebar.left", stack.parent.title || "Sidebar", rtl);
      b.addEventListener("click", () => this.openDrawer(stack.parent));
      s.leading.appendChild(b);
    }
    (top?.actions || []).forEach((a) => {
      const b = a.icon ? iconButton(a.icon, a.title, rtl) : document.createElement("button");
      if (!a.icon) {
        b.type = "button";
        b.className = "asuka-bar-button asuka-bar-text asuka-control";
        b.textContent = a.title;
      }
      if (a.role === 2) b.classList.add("asuka-destructive");
      if (a.flags & MenuFlags.Disabled) b.disabled = true;
      if (a.flags & MenuFlags.Submenu) {
        // A bar button with children opens them as a menu.
        b.setAttribute("aria-haspopup", "menu");
        b.addEventListener("click", () => this.h.menus.show(withPicks(a.items, (c) => this.h.emit(top, Event.Action, (id) => Events.action(id, c.index))), 0, 0, b));
      } else {
        b.addEventListener("click", () => this.h.emit(top, Event.Action, (id) => Events.action(id, a.index)));
      }
      s.trailing.appendChild(b);
    });
    s.search.hidden = top?.search == null || top.searchButton;
    if (top && top.search != null) {
      s.searchInput.placeholder = top.search || this.word("search");
      if (s.searchInput.value !== (top.searchText || "")) s.searchInput.value = top.searchText || "";
    }
    if (top?.barColor) bar.style.backgroundColor = this.h.css(top.barColor);
    else bar.style.backgroundColor = "";
    this.updateFooter(stack);
    this.layoutScreens(stack);
    this.updateTitle();
    this.updateGuard();
  }

  /** updateTitle makes the page's title the innermost shown stack's top screen's, or the window's. */
  updateTitle() {
    let title = "";
    const visit = (n) => {
      if (!n || (n.el && n.el.closest(".asuka-hidden-page"))) return;
      if (n.kind === Kind.Stack) {
        const t = this.topScreen(n);
        if (t?.title) title = t.title;
      }
      if (n.kind === Kind.Tabs) {
        visit(n.children[n.tabs.selected]);
        return;
      }
      for (const c of n.children) visit(c);
    };
    visit(this.h.root);
    if (!this.baseTitle) this.baseTitle = document.title;
    const app = this.h.windowTitle || this.h.options.title || this.baseTitle;
    document.title = title && title !== app ? `${title} · ${app}` : app || title;
  }

  /** slide animates a push (in comes from the trailing edge over out) or a pop (out leaves to it). */
  slide(stack, inS, outS, push, done) {
    const rtl = getComputedStyle(stack.el).direction === "rtl";
    const w = stack.frame[2] || 1;
    const away = rtl ? -w : w;
    const reduce = matchMedia("(prefers-reduced-motion: reduce)").matches;
    const opts = { duration: reduce ? 150 : 350, easing: "cubic-bezier(0.2, 0.8, 0.2, 1)" };
    const finish = () => done?.();
    if (!stack.el.isConnected) { finish(); return; }
    if (reduce) {
      (push ? inS : outS).el.animate([{ opacity: push ? 0 : 1 }, { opacity: push ? 1 : 0 }], opts).onfinish = finish;
      return;
    }
    // A screen that zooms out of a view on the screen below (zoomFrom,
    // the view's shared key) grows from it and goes back into it.
    const top = push ? inS : outS, under = push ? outS : inS;
    const src = top?.zoomFrom && under?.el ? sharedIn(under.el, top.zoomFrom) : null;
    if (src?.isConnected) {
      this.zoom(top, src, push, finish);
      return;
    }
    if (push) {
      inS.el.animate([{ transform: `translateX(${away}px)` }, { transform: "none" }], opts).onfinish = finish;
      outS?.el.animate([{ transform: "none" }, { transform: `translateX(${-away / 3}px)` }], opts);
    } else {
      outS.el.animate([{ transform: "none" }, { transform: `translateX(${away}px)` }], opts).onfinish = finish;
      inS?.el.animate([{ transform: `translateX(${-away / 3}px)` }, { transform: "none" }], opts);
    }
  }

  /**
   * zoom animates a push out of src (a view on the screen below) or a pop
   * back into it, as iOS's zoom transition and Material's container
   * transform do: the screen scales from the view's place, clipped to its
   * shape, its corners rounding, and the view hides while the screen
   * stands for it. Measured once the screen is laid out (the frames come
   * after the batch that pushed it), hidden until then.
   */
  zoom(screen, from, push, done) {
    const el = screen.el;
    if (push) el.style.opacity = "0";
    requestAnimationFrame(() => {
      el.style.opacity = "";
      const s = el.getBoundingClientRect(), r = from.getBoundingClientRect();
      if (!s.width || !s.height || !r.width || !r.height || !from.isConnected) { done(); return; }
      // Uniform scale, the screen centered on the view's center, clipped
      // to the view's rectangle (in the screen's own coordinates).
      const k = Math.max(r.width / s.width, r.height / s.height);
      const tx = r.left + r.width / 2 - s.left - (k * s.width) / 2, ty = r.top + r.height / 2 - s.top - (k * s.height) / 2;
      const l = (r.left - s.left - tx) / k, t = (r.top - s.top - ty) / k;
      const rr = (s.width - l - r.width / k), bb = (s.height - t - r.height / k);
      const radius = parseFloat(getComputedStyle(from).borderTopLeftRadius) || 12;
      const small = { transformOrigin: "0 0", transform: `translate(${tx}px, ${ty}px) scale(${k})`, clipPath: `inset(${t}px ${rr}px ${bb}px ${l}px round ${radius / k}px)` };
      const full = { transformOrigin: "0 0", transform: "none", clipPath: "inset(0px 0px 0px 0px round 0px)" };
      from.style.visibility = "hidden";
      const a = el.animate(push ? [small, full] : [full, small], { duration: 450, easing: "cubic-bezier(0.32, 0.72, 0, 1)", fill: "forwards" });
      a.onfinish = a.oncancel = () => {
        from.style.visibility = "";
        if (push) a.cancel();
        done();
      };
    });
  }

  /** goBack is the user's back on a stack: the top screen asks the core (ui.OnBack), or slides out, then the core hears it was popped. */
  goBack(stack) {
    const top = this.topScreen(stack);
    if (!top || this.live(stack) < 2) return false;
    if (top.interceptBack) {
      this.h.dispatch(Events.back(top.id));
      return true;
    }
    if (!top.backGesture && top.backGesture !== undefined) {
      // No interactive back: the back button still goes back.
    }
    this.popScreen(stack, top);
    this.h.emit(stack, Event.Popped, (id) => Events.popped(id, top.id));
    return true;
  }

  popScreen(stack, top) {
    top.leaving = true;
    top.el.classList.add("asuka-exiting");
    top.el.setAttribute("inert", "");
    const below = this.topScreen(stack);
    if (below) this.showScreen(below, true);
    this.updateHeader(stack);
    this.slide(stack, below, top, false, () => this.release(top));
  }

  showScreen(s, on) {
    s.el.classList.toggle("asuka-covered", !on);
    if (on) s.el.removeAttribute("inert"); else s.el.setAttribute("inert", "");
  }

  release(s) {
    s.el.remove();
    s.released = true;
  }

  // --- Sheets, alerts, popovers, windows ---

  present(n) {
    switch (n.kind) {
      case Kind.Sheet: this.presentSheet(n); break;
      case Kind.Alert: this.presentAlert(n); break;
      case Kind.Popover: this.h.afterCore(() => { if (!n.dying) this.presentPopover(n); }); break;
      case Kind.Window: this.presentWindow(n); break;
      case Kind.Snackbar: presentSnackbar(this.h, n, symbolSVG); break;
    }
  }

  wide() { return this.h.container.getBoundingClientRect().width >= 600; }

  presentSheet(n) {
    if (n.shown) return;
    const d = document.createElement("dialog");
    d.className = n.fullScreen ? "asuka-sheet-dialog asuka-full-screen" : "asuka-sheet-dialog";
    this.h.container.appendChild(d);
    d.appendChild(n.el);
    n.dialog = d;
    n.shown = true;
    n.heightSent = undefined;
    this.dialogs.push(n);
    this.updateGrabber(n);
    this.styleCorners(n);
    d.addEventListener("cancel", (e) => { e.preventDefault(); this.dismiss(n); });
    // A non-modal one gets no cancel: Escape in it dismisses it.
    d.addEventListener("keydown", (e) => {
      if (e.key !== "Escape" || e.defaultPrevented || d.matches(":modal") || e.target.closest?.("input, textarea")) return;
      e.preventDefault();
      this.dismiss(n);
    });
    onBackdropPress(d, () => { if (!n.fullScreen && !n.noDismiss) this.dismiss(n); });
    if (!n.fullScreen) this.dragSheet(n);
    this.openDialog(n);
    this.sizeDialog(n);
    const wide = this.wide() && !n.fullScreen;
    const begin = () => {
      n.begun = true;
      if (!matchMedia("(prefers-reduced-motion: reduce)").matches) {
        const a = d.animate(wide ? [{ opacity: 0, transform: "scale(0.96)" }, { opacity: 1, transform: "none" }] : [{ transform: "translateY(100%)" }, { transform: "none" }], { duration: 300, easing: "cubic-bezier(0.2, 0.8, 0.2, 1)" });
        this.trackSheet(n, a);
      } else this.sheetMoved(n);
    };
    if (this.fitsContent(n) || this.waitsForFit(n)) {
      // It shows at its content's size: the core's first Fit, for the
      // room reported as it was sized, begins it (fitSheet). The core
      // answers that report before anything queued after it, so a sheet
      // still waiting then gets no Fit (a core without fit sheets on the
      // web): it shows as tall as its room rather than stay hidden, a
      // modal dialog taking every press.
      d.style.visibility = "hidden";
      n.begin = begin;
      this.h.call(() => this.showSheet(n));
    } else begin();
    this.updateGuard();
  }

  /**
   * openDialog shows a sheet's dialog: modal, unless it has a detent that
   * doesn't dim (Undimmed), when it's non-modal and its own backdrop
   * (dimSheet) dims and blocks what's behind it above that detent.
   */
  openDialog(n) {
    const d = n.dialog;
    const modeless = !n.fullScreen && n.undimmed >= 0;
    if (d.open && d.matches(":modal") === !modeless) return;
    if (d.open) d.close();
    d.classList.toggle("asuka-modeless", modeless);
    if (modeless) {
      if (!n.scrim) {
        n.scrim = div("asuka-sheet-scrim");
        onScrimPress(n.scrim, () => { if (!n.noDismiss) this.dismiss(n); });
      }
      d.before(n.scrim);
      d.show();
    } else {
      this.undim(n);
      n.scrim?.remove();
      n.scrim = null;
      d.showModal();
    }
  }

  /** fitsContent reports whether n is a sheet whose one detent is fit: as tall as its content, which the core sizes. */
  fitsContent(n) { return n.kind === Kind.Sheet && fitsOnly(n.detents) && !n.fullScreen; }

  /** waitsForFit reports whether a sheet opens at a detent of its content's height (among others), which the core's Fit gives. */
  waitsForFit(n) {
    if (n.fullScreen || !hasFit(n.detents) || n.fit) return false;
    const c = this.h.container.getBoundingClientRect();
    const hs = resolveHeights(n.detents, { ...this.sheetRoom(n, c), fit: 1 }); // its content's height, the shortest it may be
    return n.detents[this.sheetAt(n, hs)]?.kind === DetentKind.Fit;
  }

  /**
   * fitSheet takes a sheet's content's size the core laid it out at
   * (WindowAction Fit: its width and height): a sheet as tall as its
   * content is sized to it, and a fit detent among others is that tall;
   * it shows the sheet the first time.
   */
  fitSheet(n, args) {
    if (args.length < 9 || args[0] !== WindowAction.Fit) return;
    const v = new DataView(args.buffer, args.byteOffset, args.byteLength);
    const w = v.getFloat32(1, true), h = v.getFloat32(5, true);
    if (w > 0 && h > 0) n.fit = [w, h];
    if (n.begin || !n.begun) this.sizeDialog(n);
    else this.moveSheet(n);
    this.showSheet(n);
  }

  /** showSheet shows a sheet as tall as its content that waits to be shown, and begins its opening. */
  showSheet(n) {
    if (!n.begin || !n.dialog) return;
    const begin = n.begin;
    n.begin = null;
    n.dialog.style.visibility = "";
    begin();
  }

  /**
   * sheetRoom is how a sheet n is shown in the container's rectangle c:
   * its mode (a bottom sheet, a card over the page, a card over a
   * Window's panel), its width, and its large and medium detents'
   * heights; fit, its content's height (0: not known yet).
   */
  sheetRoom(n, c) {
    const fit = n.fit ? n.fit[1] : 0;
    const w0 = this.panelOf(n);
    if (w0) {
      // A card over the panel's content, as a desktop's sheet over its window.
      const a = this.panelArea(w0, c);
      const large = Math.min(Math.max(a.h - 40, 200), c.height - 16);
      return { mode: "panel", area: a, w: Math.min(Math.max(a.w - 40, 280), c.width - 16), large, medium: Math.min(Math.max(a.h / 2, 200), large), fit };
    }
    if (this.wide()) {
      // A card over a wide window, as iPad's form sheets.
      return { mode: "card", w: Math.min(c.width - 80, 560), large: Math.min(c.height - 80, 720), medium: Math.min(Math.max(c.height / 2, 320), c.height - 80), fit };
    }
    const large = c.height - (this.h.safeArea()[0] + 10);
    return { mode: "bottom", w: c.width, large, medium: Math.min(Math.max(c.height / 2, 300), large), fit };
  }

  /** sheetAt is the index of the detent sheet n is at, of its heights hs: Detent's or the user's, else the shortest. */
  sheetAt(n, hs) { return n.at >= 0 && n.at < hs.length ? n.at : shortest(hs); }

  /** sheetHeights is sheet n's detents' heights now. */
  sheetHeights(n) {
    const c = this.h.container.getBoundingClientRect();
    return resolveHeights(n.detents, this.sheetRoom(n, c));
  }

  /** atDetent records that the user moved sheet n to detent i (Selected, when it's another). */
  atDetent(n, i, hs) {
    if (i === this.sheetAt(n, hs) && n.at >= 0) return;
    const was = this.sheetAt(n, hs);
    n.at = i;
    if (i !== was) this.h.emit(n, Event.Selected, (id) => Events.selected(id, i));
  }

  /** updateGrabber shows a sheet's grabber, at its top, while it has one. */
  updateGrabber(n) {
    const d = n.dialog;
    if (!d) return;
    const want = n.grabber && !n.fullScreen;
    if (want && !n.grabberEl) {
      n.grabberEl = div("asuka-grabber");
      d.appendChild(n.grabberEl);
    } else if (!want && n.grabberEl) {
      n.grabberEl.remove();
      n.grabberEl = null;
    }
  }

  /** styleCorners rounds a sheet's corners: CornerRadius, else the style sheet's. */
  styleCorners(n) {
    const d = n.dialog;
    if (!d) return;
    const r = n.corner > 0 && !n.fullScreen ? n.corner : 0;
    if (!r) d.style.borderRadius = "";
    else d.style.borderRadius = d.classList.contains("asuka-wide") || d.classList.contains("asuka-on-window") ? `${r}px` : `${r}px ${r}px 0 0`;
  }

  /** sheetChanged applies, once the core's batch is done, what changed in a shown sheet's detents. */
  sheetChanged(n) {
    if (!n.shown || n.changing) return;
    n.changing = true;
    this.h.afterCore(() => {
      n.changing = false;
      if (!n.shown || !n.dialog) return;
      this.openDialog(n);
      this.moveSheet(n);
    });
  }

  /**
   * moveSheet sizes a shown sheet again (its detents, the detent it's at,
   * its Fit changed), its height animated from what it shows (from, else
   * its height now) to its new one, its content laid out at the new one
   * at once, as iOS's sheets do.
   */
  moveSheet(n, from) {
    const d = n.dialog;
    if (!d || !n.shown || n.fullScreen || n.drag) return;
    if (from === undefined) from = d.getBoundingClientRect().height;
    n.anim?.cancel();
    n.anim = null;
    d.style.translate = "";
    this.sizeDialog(n);
    const to = parseFloat(d.style.height) || from;
    if (!n.begun || Math.abs(to - from) < 0.5 || matchMedia("(prefers-reduced-motion: reduce)").matches) {
      this.sheetMoved(n);
      return;
    }
    const a = d.animate([{ height: from + "px" }, { height: to + "px" }], { duration: 320, easing: "cubic-bezier(0.2, 0.9, 0.25, 1)" });
    n.anim = a;
    const end = () => { if (n.anim === a) n.anim = null; };
    a.onfinish = end;
    a.oncancel = end;
    this.trackSheet(n, a);
  }

  /** trackSheet follows a sheet's animation frame by frame: its height (SheetHeight) and its backdrop. */
  trackSheet(n, a) {
    const step = () => {
      if (!n.dialog) return;
      this.sheetMoved(n);
      if (a.playState === "running" || a.playState === "pending") requestAnimationFrame(step);
    };
    requestAnimationFrame(step);
    a.finished.then(() => this.sheetMoved(n), () => {});
  }

  /**
   * sheetMoved reports a sheet's height on the screen (SheetHeight, when
   * the core listens: sheet.js's shownHeight), and dims what's behind a
   * non-modal one as much as its height asks.
   */
  sheetMoved(n) {
    const d = n.dialog;
    if (!d) return;
    const c = this.h.container.getBoundingClientRect(), r = d.getBoundingClientRect();
    const h = shownHeight(!d.classList.contains("asuka-wide"), r, c.bottom);
    if (n.scrim) this.dimSheet(n, r.height);
    if (h === n.heightSent || !n.listening(Event.SheetHeight)) return;
    n.heightSent = h;
    this.h.dispatch(Events.sheetHeight(n.id, h));
  }

  /**
   * dimSheet dims what's behind a non-modal sheet shown h points tall: its
   * backdrop's opacity; dimmed, the page behind is inert and the backdrop
   * takes presses, as a modal sheet's.
   */
  dimSheet(n, h) {
    const k = dimming(this.sheetHeights(n), n.undimmed, h);
    n.scrim.style.opacity = String(k);
    const dim = k > 0.01;
    n.scrim.classList.toggle("asuka-dimming", dim);
    if (dim === !!n.inerted) return;
    if (!dim) return this.undim(n);
    n.inerted = [];
    for (const el of this.h.container.children) {
      if (el === n.dialog || el === n.scrim || el.tagName === "DIALOG" || el.inert) continue;
      el.inert = true;
      n.inerted.push(el);
    }
    if (!n.dialog.contains(document.activeElement)) n.dialog.focus({ preventScroll: true });
  }

  /** undim gives the page behind a non-modal sheet back. */
  undim(n) {
    for (const el of n.inerted || []) el.inert = false;
    n.inerted = null;
  }

  /**
   * dragSheet lets the user drag a bottom sheet between its detents: by
   * its grabber, or anywhere on it that doesn't scroll or take text, once
   * the press has moved up or down. It follows the finger, rubber-banding
   * past its tallest detent and sliding down past its shortest; let go,
   * it settles at the detent its velocity carries it to (sheet.js), or is
   * dismissed, unless NoDismiss.
   */
  dragSheet(n) {
    const d = n.dialog;
    let p = null; // the press: pointer, y0, x0, height at its start, samples
    const height = (y) => {
      const dy = p.y0 - y;
      const hs = this.sheetHeights(n);
      const top = hs[tallest(hs)];
      let v = p.h + dy;
      if (v > top) v = top + (v - top) * 0.25; // past the tallest: it resists
      return v;
    };
    const show = (v) => {
      const hs = this.sheetHeights(n);
      const low = hs[shortest(hs)];
      // Taller than its shortest: as tall as that; shorter: its shortest,
      // slid down.
      const h = Math.max(v, Math.min(low, p.h));
      d.style.height = h + "px";
      d.style.translate = h > v ? `0 ${h - v}px` : "";
      this.sheetMoved(n);
    };
    d.addEventListener("pointerdown", (e) => {
      if (e.button !== 0 || this.wide() || this.panelOf(n) || n.fullScreen || !e.isPrimary) return;
      const onGrabber = n.grabberEl && (e.target === n.grabberEl);
      if (!onGrabber && !draggableFrom(e.target, d)) return;
      p = { id: e.pointerId, y0: e.clientY, x0: e.clientX, h: d.getBoundingClientRect().height, moving: onGrabber, samples: [[e.timeStamp, e.clientY]] };
      if (onGrabber) this.beginDrag(n, e, p);
    });
    d.addEventListener("pointermove", (e) => {
      if (!p || e.pointerId !== p.id) return;
      if (!p.moving) {
        const dy = e.clientY - p.y0, dx = e.clientX - p.x0;
        if (Math.abs(dy) < 6 || Math.abs(dy) < Math.abs(dx)) {
          if (Math.abs(dx) > 10) p = null; // a horizontal swipe: not the sheet's
          return;
        }
        p.moving = true;
        this.beginDrag(n, e, p);
      }
      p.samples.push([e.timeStamp, e.clientY]);
      if (p.samples.length > 6) p.samples.shift();
      show(height(e.clientY));
    });
    const up = (e) => {
      if (!p || e.pointerId !== p.id) return;
      const q = p;
      p = null;
      if (!q.moving) return;
      n.drag = false;
      // Its velocity, points a millisecond, up positive: over the last
      // tenth of a second of samples.
      let v = 0;
      const last = q.samples[q.samples.length - 1];
      for (const s of q.samples) {
        if (last[0] - s[0] <= 100 && last[0] > s[0]) { v = (s[1] - last[1]) / (last[0] - s[0]); break; }
      }
      if (e.type === "pointercancel") v = 0;
      const now = d.getBoundingClientRect().height - (parseFloat(d.style.translate?.split(" ")[1]) || 0);
      const hs = this.sheetHeights(n);
      const i = settle(hs, now, v, !n.noDismiss);
      // A click that ends a drag isn't one.
      const eat = (c) => { c.stopPropagation(); c.preventDefault(); };
      addEventListener("click", eat, { capture: true, once: true });
      setTimeout(() => removeEventListener("click", eat, true), 0);
      if (i < 0) {
        this.dismiss(n);
        // Its onBack decides: meanwhile it goes back to where it was.
        if (n.interceptBack) this.moveSheet(n, now);
        return;
      }
      this.atDetent(n, i, hs);
      this.moveSheet(n, now);
    };
    d.addEventListener("pointerup", up);
    d.addEventListener("pointercancel", up);
  }

  /** beginDrag starts dragging sheet n: the press is the sheet's, any animation of it stops where it is. */
  beginDrag(n, e, p) {
    const d = n.dialog;
    try { d.setPointerCapture(e.pointerId); } catch {}
    if (n.anim) {
      p.h = d.getBoundingClientRect().height;
      n.anim.cancel();
      n.anim = null;
    }
    d.style.height = p.h + "px";
    n.drag = true;
  }

  sizeDialog(n) {
    const c = this.h.container.getBoundingClientRect();
    const d = n.dialog;
    if (!d) return;
    let w, h, room;
    if (n.kind === Kind.Window) {
      const wn = n.win;
      if (wn.flyout) this.placeFlyout(n, c);
      else if (wn.maximized) { wn.x = 0; wn.y = 0; wn.w = c.width; wn.h = c.height; }
      w = wn.w; h = wn.minimized ? Math.max(wn.bar, 36) : wn.h;
      d.style.left = wn.x + "px";
      d.style.top = wn.y + "px";
      const z = String(20 + this.windowLayer(n));
      d.style.zIndex = z;
      if (n.backdrop) n.backdrop.style.zIndex = z;
      d.classList.toggle("asuka-window-top", !!wn.onTop);
      d.classList.toggle("asuka-window-minimized", !!wn.minimized);
      d.classList.toggle("asuka-window-maximized", !!wn.maximized);
    } else if (n.kind === Kind.Sheet && n.fullScreen) {
      // All of the page, or of its Window's panel's content.
      const w0 = this.panelOf(n);
      const a = w0 ? this.panelArea(w0, c) : { x: c.left, y: c.top, w: c.width, h: c.height };
      d.classList.toggle("asuka-on-window", !!w0);
      w = a.w;
      h = a.h;
      d.style.left = a.x + "px";
      d.style.top = a.y + "px";
    } else if (n.kind === Kind.Sheet) {
      if (n.drag) return; // the user's finger has it: sized as it lets go
      const r = this.sheetRoom(n, c);
      d.classList.toggle("asuka-on-window", r.mode === "panel");
      d.classList.toggle("asuka-wide", r.mode !== "bottom");
      if (r.mode !== "panel") d.style.left = d.style.top = "";
      const hs = resolveHeights(n.detents, r);
      let at = this.sheetAt(n, hs);
      // The keyboard takes a bottom sheet to its tallest detent, as iOS's.
      if (r.mode === "bottom" && hs[tallest(hs)] > hs[at] && (this.h.env().keyboard || n.el.contains(document.activeElement) && matchMedia("(pointer: coarse)").matches)) {
        this.atDetent(n, tallest(hs), hs);
        at = tallest(hs);
      }
      w = r.w;
      h = hs[at];
      // A sheet as tall as its content is as big as the core laid it
      // out (fitSheet), its room what it reports: what the core fits it
      // in. Any other is laid out at its detent's height.
      if (this.fitsContent(n)) {
        room = [w, r.large];
        if (n.fit) {
          w = Math.min(n.fit[0], c.width);
          h = Math.min(n.fit[1], r.large);
        } else h = r.large;
      }
      if (r.mode === "panel") this.placeOver(d, r.area, w, h, c);
      this.styleCorners(n);
    }
    if (!room) room = [w, h];
    d.style.width = w + "px";
    d.style.height = h + "px";
    const s = n.el.style;
    const top = n.kind === Kind.Window ? n.win.bar : 0;
    if (n.kind === Kind.Window && n.win.minimized) {
      this.h.windows.report(n);
      return;
    }
    s.left = "0px"; s.top = top + "px"; s.width = w + "px"; s.height = h - top + "px";
    n.frame = [0, top, w, h - top];
    n.placed = true;
    this.report(n, room[0], room[1] - top, n.el, n.kind === Kind.Window ? n.win.safeTop : 0);
    this.h.overlays?.changed();
    if (n.kind === Kind.Sheet && !n.anim) this.sheetMoved(n);
    if (n.kind === Kind.Window) {
      this.h.windows.report(n);
      // Its sheets and alerts go with it.
      for (const x of this.dialogs) {
        if (x.winID !== n.id || x === n) continue;
        if (x.kind === Kind.Sheet) this.sizeDialog(x);
        else if (x.kind === Kind.Alert) this.placeOnWindow(x);
      }
      for (const x of this.h.nodes.values()) if (x.kind === Kind.Snackbar && x.winID === n.id) placeSnackbar(this.h, x);
    }
  }

  /**
   * panelOf is the Window node whose panel a sheet or an alert goes on:
   * its Window prop's (the window it's declared in), while that panel
   * shows; null for the main window's (the page), or a panel hidden or
   * minimized.
   */
  panelOf(n) {
    const w = this.h.nodes.get(n.winID);
    if (!w || w.kind !== Kind.Window || !w.shown || !w.dialog || !w.win || w.win.hidden || w.win.minimized) return null;
    return w;
  }

  /** panelArea is a Window panel's content, in the viewport's coordinates (c: the container's rectangle). */
  panelArea(w, c) {
    const wn = w.win;
    return { x: c.left + wn.x, y: c.top + wn.y + wn.bar, w: wn.w, h: wn.h - wn.bar };
  }

  /** placeOver puts dialog d, w by h, centered over area a, within the container's rectangle c. */
  placeOver(d, a, w, h, c) {
    const x = Math.min(Math.max(a.x + (a.w - w) / 2, c.left + 8), Math.max(c.left + 8, c.right - w - 8));
    const y = Math.min(Math.max(a.y + (a.h - h) / 2, c.top + 8), Math.max(c.top + 8, c.bottom - h - 8));
    d.style.left = x + "px";
    d.style.top = y + "px";
  }

  /** placeOnWindow puts an alert over its Window's panel, or where the page puts it. */
  placeOnWindow(n) {
    const d = n.dialog;
    if (!d) return;
    const w = this.panelOf(n);
    d.classList.toggle("asuka-on-window", !!w);
    if (!w) { d.style.left = d.style.top = ""; return; }
    const c = this.h.container.getBoundingClientRect();
    const r = d.getBoundingClientRect();
    this.placeOver(d, this.panelArea(w, c), r.width, r.height, c);
  }

  /** dismiss is the user's: the sheet's ui.OnBack asks the core, or the core hears it was dismissed. */
  dismiss(n) {
    if (n.interceptBack) {
      this.h.dispatch(Events.back(n.id));
      return;
    }
    this.h.emit(n, Event.Dismissed, Events.dismissed);
  }

  closeDialog(n) {
    const d = n.dialog;
    if (!d) return;
    n.shown = false;
    n.dialog = null;
    n.anim?.cancel();
    n.anim = null;
    n.drag = false;
    n.begun = false;
    n.grabberEl = null;
    if (n.scrim) {
      this.undim(n);
      const scrim = n.scrim;
      n.scrim = null;
      if (matchMedia("(prefers-reduced-motion: reduce)").matches) scrim.remove();
      else scrim.animate([{ opacity: scrim.style.opacity || 0 }, { opacity: 0 }], { duration: 220, fill: "forwards" }).onfinish = () => scrim.remove();
    }
    this.dialogs = this.dialogs.filter((x) => x !== n);
    d.classList.add("asuka-exiting");
    const done = () => { d.close(); d.remove(); };
    if (matchMedia("(prefers-reduced-motion: reduce)").matches || !d.isConnected) done();
    else {
      const wide = (d.classList.contains("asuka-wide") || n.kind !== Kind.Sheet) && !d.classList.contains("asuka-full-screen");
      d.animate(wide ? [{ opacity: 1 }, { opacity: 0 }] : [{ transform: "none" }, { transform: "translateY(100%)" }], { duration: 220, easing: "ease-in", fill: "forwards" }).onfinish = done;
    }
    this.updateGuard();
  }

  presentAlert(n) {
    if (n.shown) return;
    const d = document.createElement("dialog");
    const sheet = n.alertStyle === 1;
    d.className = sheet ? "asuka-alert asuka-action-sheet" : "asuka-alert";
    d.setAttribute("role", "alertdialog");
    const body = div("asuka-alert-body");
    if (n.title) { const t = div("asuka-alert-title"); t.textContent = n.title; body.appendChild(t); d.setAttribute("aria-label", n.title); }
    if (n.message) { const m = div("asuka-alert-message"); m.textContent = n.message; body.appendChild(m); }
    const inputs = sheet ? [] : this.alertFields(n, body);
    d.appendChild(body);
    const buttons = div("asuka-alert-buttons");
    const actions = n.actions?.length ? n.actions : [{ role: 0, title: this.word("ok"), icon: "", ok: true }];
    // The cancel button goes last in a sheet's list and first in a row of two, as platforms place it.
    const order = actions.map((a, i) => i);
    order.sort((a, b) => (actions[a].role === 1) - (actions[b].role === 1));
    if (!sheet && actions.length <= 2) order.sort((a, b) => (actions[b].role === 1) - (actions[a].role === 1));
    buttons.classList.toggle("asuka-stacked", sheet || actions.length > 2);
    n.alertButtons = [];
    for (const i of order) {
      const a = actions[i];
      const b = document.createElement("button");
      b.type = "button";
      b.className = "asuka-control";
      b.textContent = a.title;
      b.disabled = (a.flags & MenuFlags.Disabled) !== 0;
      n.alertButtons[i] = b;
      if (a.role === 1) b.classList.add("asuka-cancel");
      if (a.role === 2) b.classList.add("asuka-destructive");
      b.addEventListener("click", () => {
        if (!n.shown) return;
        this.closeDialog(n);
        if (a.ok) this.h.emit(n, Event.Dismissed, Events.dismissed);
        else this.h.emit(n, Event.Action, (id) => Events.action(id, i));
      });
      buttons.appendChild(b);
    }
    d.appendChild(buttons);
    this.h.container.appendChild(d);
    n.dialog = d;
    n.shown = true;
    this.dialogs.push(n);
    const cancelIdx = actions.findIndex((a) => a.role === 1);
    const cancel = () => {
      if (!n.shown) return;
      this.closeDialog(n);
      if (cancelIdx >= 0 && !actions[cancelIdx].ok) this.h.emit(n, Event.Action, (id) => Events.action(id, cancelIdx));
      else this.h.emit(n, Event.Dismissed, Events.dismissed);
    };
    d.addEventListener("cancel", (e) => { e.preventDefault(); cancel(); });
    onBackdropPress(d, () => { if (sheet) cancel(); });
    d.showModal();
    this.placeOnWindow(n);
    // Return in the last field presses the default button: the first
    // whose role is Default, if it's enabled.
    const defIdx = actions.findIndex((a) => a.role === 0 && !a.ok);
    n.alertSubmit = () => { const b = n.alertButtons[defIdx]; if (b && !b.disabled) b.click(); };
    const def = buttons.querySelector("button:not(.asuka-cancel):not(:disabled)") || buttons.querySelector("button:not(:disabled)");
    if (inputs.length) inputs[0].focus();
    else def?.focus();
    if (!matchMedia("(prefers-reduced-motion: reduce)").matches) {
      d.animate([{ opacity: 0, transform: sheet && !this.wide() ? "translateY(40px)" : "scale(1.08)" }, { opacity: 1, transform: "none" }], { duration: 200, easing: "ease-out" });
    }
    this.updateGuard();
  }

  /**
   * alertFields adds an alert's text fields to its body: inputs labeled by
   * their placeholders, of their keyboard's input mode, AutoFill's hint
   * and a password's type. Typing reports FieldChanged; Enter goes on to
   * the next field, and in the last presses the default button.
   */
  alertFields(n, body) {
    const fields = n.alertFields || [];
    if (!fields.length) return [];
    const box = div("asuka-alert-fields");
    const inputs = fields.map((f, i) => {
      const label = document.createElement("label");
      label.className = "asuka-alert-field";
      const name = document.createElement("span");
      name.className = "asuka-alert-field-name"; // read, not shown: the placeholder shows it
      name.textContent = f.placeholder;
      const el = document.createElement("input");
      el.className = "asuka-field";
      const secure = (f.flags & AlertFieldFlags.Secure) !== 0;
      el.type = secure ? "password" : ["text", "text", "text", "email", "url", "tel"][f.keyboard] || "text";
      if (!secure) el.inputMode = inputModes[f.keyboard] || "text";
      el.placeholder = f.placeholder;
      el.value = f.text;
      el.autocomplete = autocomplete[f.contentType] || f.contentType || "off";
      el.enterKeyHint = i < fields.length - 1 ? "next" : "done";
      if (secure || ["username", "email", "url", "oneTimeCode"].includes(f.contentType)) {
        el.autocapitalize = "none";
        el.spellcheck = false;
      }
      el.addEventListener("input", () => {
        this.h.emit(n, Event.FieldChanged, (id) => Events.fieldChanged(id, fieldChanged(i, el.value)));
      });
      el.addEventListener("keydown", (e) => {
        if (e.key !== "Enter" || e.isComposing) return;
        e.preventDefault();
        if (i < inputs.length - 1) { inputs[i + 1].focus(); inputs[i + 1].select(); }
        else n.alertSubmit?.();
      });
      label.append(name, el);
      box.appendChild(label);
      return el;
    });
    body.appendChild(box);
    return inputs;
  }

  presentPopover(n) {
    if (n.shown) return;
    const p = div("asuka-popover");
    p.popover = "auto";
    p.appendChild(n.el);
    this.h.container.appendChild(p);
    n.dialog = p;
    n.shown = true;
    this.dialogs.push(n);
    p.addEventListener("toggle", (e) => {
      if (e.newState === "closed" && n.shown) {
        // A click outside or Escape: light dismissed.
        n.shown = false;
        this.dialogs = this.dialogs.filter((x) => x !== n);
        if (n.interceptBack) {
          this.h.dispatch(Events.back(n.id));
          p.showPopover();
          n.shown = true;
          this.dialogs.push(n);
          return;
        }
        this.h.emit(n, Event.Dismissed, Events.dismissed);
      }
    });
    p.showPopover();
    this.placePopover(n);
    this.updateGuard();
  }

  placePopover(n) {
    const p = n.dialog;
    if (!p) return;
    const w = n.pop.w, h = n.pop.h;
    const c = this.h.container.getBoundingClientRect();
    const a = this.h.nodes.get(n.pop.anchor);
    const r = a?.el?.getBoundingClientRect() || { left: c.left + c.width / 2, right: c.left + c.width / 2, top: c.top + c.height / 3, bottom: c.top + c.height / 3, width: 0 };
    let x = r.left + r.width / 2 - w / 2;
    x = Math.min(Math.max(x, c.left + 8), c.right - w - 8);
    let y = r.bottom + 8;
    if (y + h > c.bottom - 8 && r.top - 8 - h >= c.top + 8) y = r.top - 8 - h;
    p.style.left = x + "px";
    p.style.top = y + "px";
    p.style.width = w + "px";
    p.style.height = h + "px";
    const s = n.el.style;
    s.left = "0px"; s.top = "0px"; s.width = w + "px"; s.height = h + "px";
    n.frame = [0, 0, w, h];
    n.placed = true;
    this.report(n, w, h, p);
    this.h.overlays?.changed();
  }

  presentWindow(n) {
    if (n.shown) return;
    const c = this.h.container.getBoundingClientRect();
    const cfg = n.win.cfg || decodeWindowConfig(new Uint8Array(0));
    n.win.cfg = cfg;
    // A flyout and a panel are frameless: no title bar, not moved.
    const flyout = !!(cfg.flags & Flag.Flyout), frameless = flyout || !!(cfg.flags & Flag.Panel);
    const hiddenBar = !frameless && cfg.titleBar !== TitleBar.Default;
    const barH = 36, bar = hiddenBar || frameless ? 0 : barH;
    const w = Math.min(n.win.width || (flyout ? 320 : 480), c.width - 16), h = Math.min((n.win.height || (flyout ? 400 : 600)) + bar, c.height - 16);
    n.win = { ...n.win, w, h, x: 0, y: 0, bar, safeTop: hiddenBar ? barH : 0, maxWidth: cfg.maxWidth, maxHeight: cfg.maxHeight,
      hidden: false, minimized: false, maximized: false, onTop: !!(cfg.flags & Flag.AlwaysOnTop),
      cascade: this.dialogs.filter((x) => x.kind === Kind.Window && !transient(x)).length,
      flyout: flyout ? n.win.flyout || decodeFlyout(new Uint8Array(0)) : null, want: flyout ? { w: n.win.width || 320, h: n.win.height || 400 } : null,
      autoPlaced: false, fitted: false, clickThrough: !!(cfg.flags & Flag.ClickThrough) };
    const d = div("asuka-window");
    d.setAttribute("role", "dialog");
    d.tabIndex = -1;
    d.classList.toggle("asuka-flyout", flyout);
    d.classList.toggle("asuka-window-panel", frameless && !flyout);
    d.classList.toggle("asuka-window-click-through", n.win.clickThrough);
    let title = null, name = null;
    if (!frameless) {
      title = div("asuka-window-bar");
      title.classList.toggle("asuka-window-bar-hidden", hiddenBar);
      name = div("asuka-window-title");
      name.textContent = windowTitle(n);
      title.append(name);
      if (!(cfg.flags & Flag.NoClose)) {
        const close = iconButton("xmark", "Close", false);
        close.addEventListener("click", () => this.h.windows.userClose(n));
        title.append(close);
      }
      d.append(title);
    } else if (n.title) d.setAttribute("aria-label", n.title);
    d.append(n.el);
    const bg = this.h.windows.background(n);
    if (bg) d.style.background = bg;
    if (cfg.flags & Flag.Modal) {
      // Modal: the page under it takes no input until it closes.
      n.backdrop = div("asuka-window-backdrop");
      this.h.container.appendChild(n.backdrop);
    }
    const resizable = !(cfg.flags & Flag.FixedSize) && !flyout;
    if (resizable) {
      const grip = div("asuka-window-grip");
      d.appendChild(grip);
      this.drag(grip, (dx, dy, at) => {
        const wn = n.win;
        if (wn.maximized) return;
        at.w ??= wn.w;
        at.h ??= wn.h - wn.bar;
        wn.w = this.h.windows.clamp(at.w + dx, wn.minWidth || 200, wn.maxWidth);
        wn.h = this.h.windows.clamp(at.h + dy, wn.minHeight || 120, wn.maxHeight) + wn.bar;
        this.sizeDialog(n);
      }, () => this.h.windows.save(n));
    }
    this.h.container.appendChild(d);
    n.dialog = d;
    n.winTitle = name;
    n.shown = true;
    this.dialogs.push(n);
    if (title) {
      this.drag(title, (dx, dy, at) => {
        const wn = n.win;
        if (wn.maximized) return;
        at.x ??= wn.x;
        at.y ??= wn.y;
        wn.x = at.x + dx;
        wn.y = at.y + dy;
        this.sizeDialog(n);
      }, () => this.h.windows.save(n));
    }
    if (title && resizable && !(cfg.flags & Flag.NoMaximize)) {
      title.addEventListener("dblclick", (e) => {
        if (e.target.closest("button")) return;
        this.h.windows.maximize(n, !n.win.maximized);
        this.sizeDialog(n);
        this.h.windows.save(n);
      });
    }
    // The window clicked comes to the front; its keyboard focus is reported.
    d.addEventListener("pointerdown", () => this.raiseWindow(n));
    d.addEventListener("focusin", () => this.h.windows.report(n));
    d.addEventListener("focusout", () => queueMicrotask(() => this.h.windows.report(n)));
    const restored = !flyout && this.h.windows.restore(n);
    if (!restored) {
      // Placed where it opens; a window sized to its content again at
      // its first size, which comes before the page draws it.
      n.win.autoPlaced = !flyout && !(cfg.flags & Flag.Positioned);
      this.placeNew(n);
      if (cfg.flags & Flag.Maximized && !frameless) this.h.windows.maximize(n, true);
    }
    if (cfg.flags & Flag.Hidden) this.h.windows.setHidden(n, true);
    else this.raiseWindow(n);
    this.sizeDialog(n);
    this.updateGuard();
    // A flyout or a panel takes the keyboard as it shows, once its content is in.
    if (frameless && !n.win.hidden) this.h.afterCore(() => { if (n.dialog === d && !n.win.hidden) focusIn(d); });
  }

  /**
   * placeNew places a Window's panel where one opens: where its options
   * say, centered a third of the way down for a panel, else centered,
   * each one opened after another a little lower and to the right.
   */
  placeNew(n) {
    const wn = n.win, f = wn.cfg?.flags || 0;
    if (wn.flyout) return;
    if (f & Flag.Positioned) { wn.x = wn.cfg.x; wn.y = wn.cfg.y; return; }
    const c = this.h.container.getBoundingClientRect();
    const w = wn.w, h = wn.h;
    if (f & Flag.Panel) {
      ({ x: wn.x, y: wn.y } = center(w, h, { x: 0, y: 0, w: c.width, h: c.height }));
    } else if (f & Flag.Centered) {
      wn.x = Math.max(0, (c.width - w) / 2); wn.y = Math.max(0, (c.height - h) / 2);
    } else {
      wn.x = Math.max(8, (c.width - w) / 2 + wn.cascade * 24); wn.y = Math.max(8, (c.height - h) / 2 + wn.cascade * 24);
    }
  }

  /**
   * placeFlyout places a flyout against its anchor, within the app's
   * area: a rectangle of its parent's content (a Window's, the root's),
   * or the top right corner for a tray icon.
   */
  placeFlyout(n, c) {
    const wn = n.win, f = wn.flyout;
    const work = { x: 8, y: 8, w: Math.max(0, c.width - 16), h: Math.max(0, c.height - 16) };
    let anchor;
    if (f.tray) anchor = trayAnchor(c.width);
    else {
      const p = this.h.nodes.get(wn.cfg?.parent) || this.h.root;
      const r = p?.el?.getBoundingClientRect() || c;
      anchor = { x: r.left - c.left + f.x, y: r.top - c.top + f.y, w: f.width, h: f.height };
    }
    const r = place(anchor, wn.want.w, wn.want.h, f.placement, f.gap, work);
    wn.x = r.x; wn.y = r.y; wn.w = r.w; wn.h = r.h;
  }

  /**
   * windowLayer is how high a Window's panel goes: a flyout's and a
   * panel's over those always on top, over the others; one belonging to
   * another (a child, a modal one, a flyout) at least as high as it.
   */
  windowLayer(n) {
    let l = 0;
    for (let x = n, i = 0; x && x.kind === Kind.Window && x.win && i < 64; x = this.h.nodes.get(x.win.cfg?.parent), i++) {
      l = Math.max(l, transient(x) ? 2 : x.win.onTop ? 1 : 0);
    }
    return l;
  }

  /** belongsTo reports whether Window x is n's, or one of its own's (its Config's Parent). */
  belongsTo(x, n) {
    for (let p = this.h.nodes.get(x.win?.cfg?.parent), i = 0; p && i < 64; p = this.h.nodes.get(p.win?.cfg?.parent), i++) {
      if (p === n) return true;
      if (p.kind !== Kind.Window) return false;
    }
    return false;
  }

  /** raiseWindow brings a Window's panel to the front: under those higher (windowLayer) and its own. */
  raiseWindow(n) {
    const c = this.h.container;
    const tail = [n.backdrop, n.dialog];
    const l = this.windowLayer(n);
    for (const x of this.dialogs) {
      if (x !== n && x.kind === Kind.Window && x.dialog && (this.windowLayer(x) > l || this.belongsTo(x, n))) tail.push(x.backdrop, x.dialog);
    }
    const els = tail.filter(Boolean);
    // Moved only if they aren't where they go already: a press whose
    // element moves in the page gets no click.
    let at = c.lastElementChild;
    let placed = true;
    for (let i = els.length - 1; i >= 0; i--, at = at?.previousElementSibling) {
      if (at !== els[i]) { placed = false; break; }
    }
    if (!placed) for (const el of els) c.appendChild(el);
  }

  /**
   * drag calls move(dx, dy, at) as the pointer moves after a primary
   * press on handle by one pointer (not on a button in it; other pointers
   * are ignored until it's released): dx, dy from where it pressed, and
   * at, an object kept for the drag, where move keeps what it began from.
   * move works from what it keeps in at, so what it drags follows the
   * pointer: past a limit it waits for the pointer to come back. end, if
   * given, is called as the pointer is released or cancelled.
   */
  drag(handle, move, end) {
    let id = null, start = null, at = null;
    handle.addEventListener("pointerdown", (e) => {
      if (start || e.button !== 0 || e.target.closest("button")) return;
      id = e.pointerId;
      start = [e.clientX, e.clientY];
      at = {};
      handle.setPointerCapture(e.pointerId);
    });
    handle.addEventListener("pointermove", (e) => {
      if (start && e.pointerId === id) move(e.clientX - start[0], e.clientY - start[1], at);
    });
    const stop = (e) => {
      if (!start || e.pointerId !== id) return;
      start = null;
      if (end) end();
    };
    handle.addEventListener("pointerup", stop);
    handle.addEventListener("pointercancel", stop);
  }

  // --- SplitView ---

  drawerButton(stack) {
    const p = stack.parent;
    return p?.kind === Kind.Split && !p.split.beside && this.live(stack) <= 1;
  }

  layoutSplit(n) {
    const [, , w, h] = n.frame;
    const s = n.split;
    const beside = w >= 700;
    if (beside !== s.beside) {
      s.beside = beside;
      n.el.classList.toggle("asuka-split-beside", beside);
      this.closeDrawer(n);
      for (const c of n.children) if (c.kind === Kind.Stack && c.stack) this.updateHeader(c);
    }
    const side = beside ? sidebarWidth : 0;
    s.sidebar.style.width = (beside ? sidebarWidth : Math.min(sidebarWidth + 40, w - 56)) + "px";
    const rtl = getComputedStyle(n.el).direction === "rtl";
    for (const c of n.children) {
      if (!c.el) continue;
      const st = c.el.style;
      st.left = (rtl ? 0 : side) + "px";
      st.top = "0px";
      st.width = w - side + "px";
      st.height = h + "px";
      c.frame = [rtl ? 0 : side, 0, w - side, h];
      c.placed = true;
      if (c.kind === Kind.Stack) this.layoutScreens(c);
    }
  }

  openDrawer(n) {
    n.el.classList.add("asuka-drawer-open");
    n.split.sidebar.removeAttribute("inert");
    this.dialogs.push(n);
    this.updateGuard();
  }

  closeDrawer(n) {
    n.el.classList.remove("asuka-drawer-open");
    const i = this.dialogs.indexOf(n);
    if (i >= 0) this.dialogs.splice(i, 1);
    this.updateGuard();
  }

  // --- Back ---

  /** canGoBack: there's a dialog to close or a stack to pop (unrouted: one a Router doesn't route). */
  canGoBack(unrouted) {
    if (this.dialogs.some((d) => !(unrouted && d.routed))) return true;
    return !!this.innermostStack(unrouted);
  }

  /** innermostStack is the innermost shown stack that can pop (unrouted: of those a Router doesn't route). */
  innermostStack(unrouted) {
    let found = null;
    const visit = (n) => {
      if (!n) return;
      if (n.kind === Kind.Tabs) { visit(n.children[n.tabs.selected]); return; }
      if (n.kind === Kind.Stack) {
        if (this.live(n) > 1 && !(unrouted && n.routed)) found = n;
        visit(this.topScreen(n));
        return;
      }
      for (const c of n.children) visit(c);
    };
    const top = this.dialogs[this.dialogs.length - 1];
    visit(top ? top : this.h.root);
    return found;
  }

  /** back is the user's back: the newest dialog closes, or the innermost stack pops. */
  back() {
    const top = this.dialogs[this.dialogs.length - 1];
    const stack = this.innermostStack();
    if (stack) return this.goBack(stack);
    if (top) {
      if (top.kind === Kind.Split) this.closeDrawer(top);
      else if (top.kind === Kind.Alert) top.dialog?.dispatchEvent(new window.Event("cancel"));
      else if (top.kind === Kind.Popover) top.dialog?.hidePopover();
      else if (top.kind === Kind.Window && transient(top)) this.h.windows.userClose(top);
      else this.dismiss(top);
      return true;
    }
    if (this.h.root?.interceptBack) {
      this.h.dispatch(Events.back(this.h.root.id));
      return true;
    }
    return false;
  }

  /** backExit: the app's OnBack let the user's back go on from the root: the page goes back. */
  backExit() {
    this.leaving = true;
    history.back();
  }

  /**
   * transientFor is the flyout or panel an Escape typed at t goes to: the
   * one t is in, or with the keyboard in none of the windows, the newest
   * window if it's one.
   */
  transientFor(t) {
    const el = t?.nodeType === 1 ? t : null;
    for (let i = this.dialogs.length - 1; i >= 0; i--) {
      const x = this.dialogs[i];
      if (x.kind !== Kind.Window || !x.dialog || x.win.hidden) continue;
      if (el && x.dialog.contains(el)) return transient(x) ? x : null;
    }
    if (el?.closest(".asuka-window")) return null;
    const top = this.dialogs[this.dialogs.length - 1];
    return top?.kind === Kind.Window && top.dialog && !top.win.hidden && transient(top) ? top : null;
  }

  /**
   * pressOutside closes, as the user closes them, the flyouts and panels
   * a press lands outside of: not in one of its own flyouts or modal
   * windows, nor over everything (a sheet, an alert, a popover, a menu).
   */
  pressOutside(e) {
    const el = e.target?.nodeType === 1 ? e.target : null;
    if (el?.closest("dialog, [popover]")) return;
    for (let i = this.dialogs.length - 1; i >= 0; i--) {
      const n = this.dialogs[i];
      if (n.kind !== Kind.Window || !n.shown || !n.dialog || n.win.hidden || !transient(n)) continue;
      if (el && this.within(n, el)) continue;
      this.h.windows.userClose(n);
    }
  }

  /** within reports whether el is in Window n's panel, or a modal window or a flyout of its own over it. */
  within(n, el) {
    if (n.dialog.contains(el)) return true;
    for (const x of this.dialogs) {
      if (x === n || x.kind !== Kind.Window || !x.dialog || x.win.hidden) continue;
      if (!(x.win.cfg?.flags & (Flag.Modal | Flag.Flyout)) || !this.belongsTo(x, n)) continue;
      if (x.dialog.contains(el) || x.backdrop?.contains(el)) return true;
    }
    return false;
  }

  key(e) {
    if (e.defaultPrevented) return;
    const mac = /Mac|iPhone|iPad/.test(navigator.platform);
    const k = keyOf(e, mac);
    if (k?.mods === 1 && k.names.includes("a") && this.selectAll(e.composedPath()[0])) { e.preventDefault(); return; }
    // An app in an element of a page (not the whole page) takes the keys typed in it.
    if (!this.h.options.fullPage && !this.h.container.contains(e.target)) return;
    const backKey = (e.altKey && e.key === "ArrowLeft" && !mac) || (e.metaKey && e.key === "[" && mac) || e.key === "BrowserBack";
    const escape = e.key === "Escape" && !this.dialogs.some((d) => d.dialog?.matches?.(":modal") || d.kind === Kind.Popover);
    // A flyout or a panel with the keyboard closes as the user closes it,
    // from a text field in it too (a launcher's), unless a stack in it
    // goes back.
    const f = escape ? this.transientFor(e.target) : null;
    if (f) {
      e.preventDefault();
      const stack = this.dialogs[this.dialogs.length - 1] === f ? this.innermostStack() : null;
      if (stack) this.goBack(stack);
      else this.h.windows.userClose(f);
      return;
    }
    if (escape && e.target.closest?.("input, textarea")) { e.target.blur(); return; }
    if (backKey || escape) {
      if (this.back()) e.preventDefault();
    }
  }

  /**
   * selectAll selects all of the selectable text last pressed, as a
   * desktop's text view does, where the browser's select all takes in
   * every one on the page. It says whether it did: not from a text field,
   * nor for a text gone, covered, or changed (a list's row is reused).
   */
  selectAll(target) {
    const text = this.pressed;
    if (!text || target.isContentEditable || target.closest?.("input, textarea")) return false;
    const modal = this.dialogs.findLast((d) => d.dialog?.matches?.(":modal"))?.dialog;
    if (!this.h.container.contains(text) || text.textContent !== this.pressedText || text.closest("[inert]") || (modal && !modal.contains(text))) return false;
    getSelection().selectAllChildren(text);
    return true;
  }

  /**
   * updateGuard keeps a history entry for the app's back while there's
   * somewhere to go back to, so the browser's back button (and a phone's
   * back gesture) goes back in the app.
   */
  updateGuard() {
    if (!this.h.options.fullPage) return;
    queueMicrotask(() => {
      // What a Router routes goes back through its own entries.
      const want = this.canGoBack(true) || !!this.h.root?.interceptBack;
      if (this.routes) {
        this.routes.guard(want);
        return;
      }
      if (want && !this.guard && !this.dropping) {
        history.pushState({ asuka: true }, "");
        this.guard = true;
      } else if (!want && this.guard && history.state?.asuka && !this.dropping) {
        // Once: the guard is gone as this back's popstate comes.
        this.guard = false;
        this.dropping = true;
        history.back();
      }
    });
  }

  popstate(e) {
    if (this.routes) {
      if (!this.leaving) this.routes.popstate(e);
      return;
    }
    if (this.dropping) {
      this.dropping = false;
      this.updateGuard(); // something to go back to came meanwhile
      return;
    }
    if (this.leaving) return;
    if (!this.guard) return;
    this.guard = false;
    this.h.afterCore(() => {
      this.back();
      this.updateGuard();
    });
  }

  /**
   * location follows a Router's Location command: the main window's goes
   * to the page's address and history (a page the app fills; an app in an
   * element of a page keeps it to itself), a Window panel's is kept with
   * where the panel was (its StateKey's, in localStorage).
   */
  location(n, args) {
    const l = decodeLocation(args);
    if (n.kind === Kind.Window) {
      const k = l.window;
      if (k) try { localStorage.setItem(this.h.prefix() + "route." + k, JSON.stringify({ href: l.href, state: l.state })); } catch {}
      return;
    }
    this.mainRoute = { href: l.href, state: l.state };
    this.mainID = n.id;
    if (!this.h.options.fullPage) return;
    if (!this.routes) {
      this.routes = new RouteHistory(window, {
        located: (href, state) => {
          this.mainRoute = { href, state };
          this.h.dispatch(Events.location(this.mainID, encodeLocationEvent(href, state)));
        },
        guardBack: () => this.h.afterCore(() => { this.back(); this.updateGuard(); }),
      });
      // The guard of before (a dialog open as the router mounted) goes.
      if (this.guard && history.state?.asuka === true) this.guard = false;
    }
    this.routes.apply(l);
  }

  /**
   * savedLocation is where a window's Router was left (host.Locator): the
   * main window's, the page's address and the state its entry kept; a
   * Window panel's, what its StateKey kept. null: none.
   */
  savedLocation(key) {
    const main = !key || key === (this.mainKey || "main");
    if (main) {
      if (this.routes) return this.routes.location();
      if (!this.h.options.fullPage) return this.mainRoute || null;
      const st = history.state?.asuka;
      const r = new RouteHistory(window, { located() {}, guardBack() {} });
      return { href: r.href(), state: (st && typeof st === "object" && st.route) || "" };
    }
    try {
      const v = localStorage.getItem(this.h.prefix() + "route." + key);
      return v ? JSON.parse(v) : null;
    } catch {
      return null;
    }
  }

  /** edgeSwipe: a touch from the leading edge, moving across, goes back in the innermost stack. */
  edgeSwipe() {
    let start = null;
    const c = this.h.container;
    c.addEventListener("pointerdown", (e) => {
      if (e.pointerType !== "touch") return;
      const r = c.getBoundingClientRect();
      const rtl = this.h.rtl;
      const edge = rtl ? r.right - e.clientX : e.clientX - r.left;
      start = edge < 20 ? { x: e.clientX, y: e.clientY, rtl } : null;
    });
    c.addEventListener("pointerup", (e) => {
      if (!start) return;
      const dx = (e.clientX - start.x) * (start.rtl ? -1 : 1), dy = Math.abs(e.clientY - start.y);
      start = null;
      if (dx > 80 && dy < dx / 2) {
        const stack = this.innermostStack();
        const top = stack && this.topScreen(stack);
        if (top && top.backGesture !== false) this.goBack(stack);
      }
    });
  }

  fieldFocused(n, on) {
    if (on) for (const d of this.dialogs) if (d.kind === Kind.Sheet && d.el.contains(n.el) && !d.fullScreen) this.h.afterCore(() => this.moveSheet(d));
    if (n.accessory) {
      const a = this.h.nodes.get(n.accessory);
      if (a) showAccessory(this.h, a, on);
    }
  }
}

function showAccessory(h, a, on) {
  if (!matchMedia("(pointer: coarse)").matches) return; // no on-screen keyboard
  a.el.classList.toggle("asuka-accessory-shown", on);
  if (!a.el.isConnected) h.container.appendChild(a.el);
  const place = () => {
    const vv = window.visualViewport;
    const bottom = vv ? window.innerHeight - (vv.height + vv.offsetTop) : 0;
    a.el.style.bottom = Math.max(0, bottom) + "px";
  };
  place();
  if (on) {
    a.place = place;
    window.visualViewport?.addEventListener("resize", place);
  } else if (a.place) {
    window.visualViewport?.removeEventListener("resize", a.place);
  }
}

// --- The kinds ---

const stack = {
  prop(h, n, p, v) {
    if (p === P.Stack.Routed) { n.routed = !!v; h.nav.updateGuard(); }
  },
  create(h, n) {
    const el = own(n, div("asuka-stack"));
    const bar = div("asuka-bar");
    const row = div("asuka-bar-row");
    const leading = div("asuka-bar-leading");
    const title = div("asuka-bar-title");
    title.setAttribute("role", "heading");
    title.setAttribute("aria-level", "1");
    const trailing = div("asuka-bar-trailing");
    row.append(leading, title, trailing);
    const search = div("asuka-bar-search");
    const input = document.createElement("input");
    input.type = "search";
    input.className = "asuka-search asuka-control";
    input.enterKeyHint = "search";
    search.appendChild(input);
    search.hidden = true;
    bar.append(row, search);
    bar.hidden = true;
    el.appendChild(bar);
    const foot = div("asuka-bar asuka-toolbar");
    foot.setAttribute("role", "toolbar");
    foot.hidden = true;
    el.appendChild(foot);
    const fab = document.createElement("button");
    fab.type = "button";
    fab.className = "asuka-fab asuka-control";
    fab.hidden = true;
    el.appendChild(fab);
    n.stack = { bar, leading, title, trailing, search, searchInput: input, foot, fab, footItems: [], scrollY: new WeakMap(), fabFolded: false };
    el.addEventListener("scroll", (e) => h.nav.scrolled(n, e), true);
    input.addEventListener("input", () => {
      const top = h.nav.topScreen(n);
      if (!top) return;
      top.searchText = input.value;
      h.emit(top, Event.TextChanged, (id) => Events.textChanged(id, input.value));
    });
    input.addEventListener("keydown", (e) => {
      const top = h.nav.topScreen(n);
      if (e.key === "Enter" && !e.isComposing && top) h.emit(top, Event.Submit, Events.submit);
    });
  },
  insert(h, p, c, i) {
    c.leaving = false;
    const top = h.nav.topScreen(p) === c ? null : null;
    const below = p.children.filter((s) => s !== c && !s.leaving);
    const isTop = p.children.indexOf(c) === p.children.length - 1;
    const prevTop = isTop ? below[below.length - 1] : null;
    // Above the screens before it, below the bar.
    let next = null;
    for (let k = i + 1; k < p.children.length; k++) if (p.children[k].el?.parentNode === p.el) { next = p.children[k].el; break; }
    p.el.insertBefore(c.el, next || p.stack.bar);
    h.nav.updateHeader(p);
    if (isTop) {
      if (prevTop) {
        h.nav.showScreen(prevTop, true);
        const instant = p.instant || !p.shownOnce;
        if (!instant) h.nav.slide(p, c, prevTop, true, () => { if (h.nav.topScreen(p) !== prevTop) h.nav.showScreen(prevTop, false); });
        else h.nav.showScreen(prevTop, false);
      }
      p.instant = false;
    } else {
      h.nav.showScreen(c, false);
    }
    p.shownOnce = true;
    return true;
  },
  remove(h, p, c) {
    c.el?.remove();
    h.nav.updateHeader(p);
    return true;
  },
  frame(h, n, x, y, w, hh) {
    h.place(n, x, y, w, hh);
    h.nav.layoutScreens(n);
    return true;
  },
  command(h, n, cmd) {
    if (cmd === Command.Replace) { n.instant = true; return true; }
    return false;
  },
  measure() { return [0, 0]; },
};

const screen = {
  create(h, n) {
    own(n, div("asuka-screen"));
    n.title = "";
    n.actions = [];
    n.search = null;
    n.backGesture = true;
  },
  prop(h, n, p, v) {
    switch (p) {
      case P.Screen.Title: n.title = v; break;
      case P.Screen.Actions: n.actions = decodeActions(v); break;
      case P.Screen.BackGesture: n.backGesture = !!v; return;
      case P.Screen.ZoomFrom: n.zoomFrom = v || ""; return;
      case P.Screen.Icon: n.icon = v; break;
      case P.Screen.Search: n.search = v; break;
      case P.Screen.SearchText: n.searchText = v; break;
      case P.Screen.SearchButton: n.searchButton = !!v; break;
      case P.Screen.BarColor: n.barColor = v; break;
      case P.Screen.Toolbar: n.toolbar = decodeActions(v); break;
      case P.Screen.Primary: n.primary = decodeActions(v)[0] || null; break;
      case P.Screen.PrimaryExtended: n.primaryExtended = !!v; break;
      case P.Screen.Badge:
        // A tab's badge changes alone: the tab bar isn't made again.
        n.badge = v;
        if (n.parent?.kind === Kind.Tabs && n.tabButton) h.nav.showBadge(n.tabButton, n.title, v, "asuka-tab-badge");
        return;
      default: return;
    }
    const parent = n.parent;
    if (parent?.kind === Kind.Stack) h.nav.updateHeader(parent);
    if (parent?.kind === Kind.Tabs) parent.tabs.render(h, parent);
  },
  frame() { return true; }, // sized by the host
  destroy(h, n) {
    const p = n.parent;
    if (p?.kind === Kind.Stack) {
      const wasTop = h.nav.topScreen(p) === n;
      if (n.leaving) {
        // The user popped it: it's sliding out already.
        p.children.splice(p.children.indexOf(n), 1);
        n.parent = null;
        h.nav.updateHeader(p);
        return true;
      }
      p.children.splice(p.children.indexOf(n), 1);
      n.parent = null;
      if (wasTop && !p.instant && p.el.isConnected && h.nav.topScreen(p)) {
        // Popped by the app: it slides out, then goes.
        n.leaving = true;
        p.children.push(n);
        n.parent = p;
        h.nav.popScreen(p, n);
        p.children.splice(p.children.indexOf(n), 1);
        n.parent = null;
        h.nav.updateHeader(p);
        return true;
      }
      const below = h.nav.topScreen(p);
      if (below) h.nav.showScreen(below, true);
      n.el.remove();
      h.nav.updateHeader(p);
      return true;
    }
    if (p?.kind === Kind.Tabs) {
      p.children.splice(p.children.indexOf(n), 1);
      n.parent = null;
      n.el.remove();
      p.tabs.render(h, p);
      return true;
    }
    return false;
  },
  measure() { return [0, 0]; },
};

const tabs = {
  create(h, n) {
    const el = own(n, div("asuka-tabs"));
    const bar = div("asuka-tabbar");
    bar.setAttribute("role", "tablist");
    el.appendChild(bar);
    n.tabs = {
      bar,
      selected: 0,
      render(h, n) {
        bar.textContent = "";
        const rtl = getComputedStyle(n.el).direction === "rtl";
        n.children.forEach((s, i) => {
          const b = document.createElement("button");
          b.type = "button";
          b.className = "asuka-tab asuka-control";
          b.setAttribute("role", "tab");
          b.dataset.title = s.title;
          b.setAttribute("aria-selected", String(i === this.selected));
          if (s.icon) {
            const sym = symbolSVG(this.selected === i ? s.icon + ".fill" : s.icon, rtl) || symbolSVG(s.icon, rtl);
            if (sym) b.appendChild(sym);
          }
          const t = document.createElement("span");
          t.textContent = s.title;
          b.appendChild(t);
          h.nav.showBadge(b, s.title, s.badge, "asuka-tab-badge");
          s.tabButton = b;
          b.addEventListener("click", () => {
            if (this.selected === i) {
              // Tapping the selected tab again pops its stack to its root, as UIKit's does.
              return;
            }
            this.selected = i;
            this.show(h, n);
            h.emit(n, Event.Selected, (id) => Events.selected(id, i));
          });
          bar.appendChild(b);
        });
        bar.style.paddingBottom = (h.nav.touchesBottom(n) ? h.safeArea()[2] : 0) + "px";
        this.show(h, n);
      },
      show(h, n) {
        n.children.forEach((s, i) => {
          s.el.classList.toggle("asuka-hidden-page", i !== this.selected);
          if (i !== this.selected) s.el.setAttribute("inert", ""); else s.el.removeAttribute("inert");
        });
        [...bar.children].forEach((b, i) => b.setAttribute("aria-selected", String(i === this.selected)));
        h.nav.updateTitle();
        h.nav.updateGuard();
      },
    };
  },
  prop(h, n, p, v) {
    if (p === P.Tabs.Selected) {
      n.tabs.selected = v;
      n.tabs.render(h, n);
    }
  },
  insert(h, p, c, i) {
    let next = null;
    for (let k = i + 1; k < p.children.length; k++) if (p.children[k].el?.parentNode === p.el) { next = p.children[k].el; break; }
    p.el.insertBefore(c.el, next || p.tabs.bar);
    p.tabs.render(h, p);
    h.nav.layoutScreens(p);
    return true;
  },
  remove(h, p, c) {
    c.el.remove();
    p.tabs.render(h, p);
    return true;
  },
  frame(h, n, x, y, w, hh) {
    h.place(n, x, y, w, hh);
    h.nav.layoutScreens(n);
    n.tabs.bar.style.paddingBottom = (h.nav.touchesBottom(n) ? h.safeArea()[2] : 0) + "px";
    return true;
  },
  measure() { return [0, 0]; },
};

const sheet = {
  create(h, n) {
    own(n, div("asuka-sheet"));
    n.detents = [];
    n.at = -1; // the detent it's at (Detent, or where the user left it): -1, its shortest
    n.undimmed = -1; // the tallest detent that doesn't dim: -1, none
    n.corner = 0;
  },
  prop(h, n, p, v) {
    switch (p) {
      case P.Sheet.Detents: n.detents = decodeDetents(v); h.nav.sheetChanged(n); break;
      case P.Sheet.Detent: n.at = Number(v) - 1; h.nav.sheetChanged(n); break;
      case P.Sheet.Undimmed: n.undimmed = Number(v) - 1; h.nav.sheetChanged(n); break;
      case P.Sheet.CornerRadius: n.corner = v; h.nav.styleCorners(n); break;
      case P.Sheet.NoDismiss: n.noDismiss = !!v; break;
      case P.Sheet.Grabber: n.grabber = !!v; h.nav.updateGrabber(n); break;
      case P.Sheet.Window: n.winID = v; break; // the window it's declared in: the root's, a Window's
      case P.Sheet.FullScreen: n.fullScreen = !!v; break; // before Present
      case P.Sheet.Routed: n.routed = !!v; break; // a Router's: the history goes back from it
    }
  },
  frame() { return true; },
  destroy(h, n) {
    h.nav.closeDialog(n);
    return true;
  },
  measure() { return [0, 0]; },
};

const alert = {
  create(h, n) {
    n.el = null;
    n.title = "";
    n.message = "";
    n.actions = [];
    n.alertStyle = 0;
  },
  prop(h, n, p, v) {
    if (p === P.Alert.Title) n.title = v;
    if (p === P.Alert.Message) n.message = v;
    if (p === P.Alert.Buttons) {
      n.actions = decodeActions(v);
      // Showing, its buttons follow their titles and Disabled.
      if (n.shown) n.actions.forEach((a, i) => {
        const b = n.alertButtons?.[i];
        if (b) { b.textContent = a.title; b.disabled = (a.flags & MenuFlags.Disabled) !== 0; }
      });
    }
    if (p === P.Alert.Style) n.alertStyle = v;
    if (p === P.Alert.Window) n.winID = v;
    if (p === P.Alert.Fields) n.alertFields = decodeAlertFields(v);
  },
  common() { return true; },
  destroy(h, n) {
    if (n.shown) h.nav.closeDialog(n);
    return true;
  },
  measure() { return [0, 0]; },
};

const popover = {
  create(h, n) {
    own(n, div("asuka-popover-content"));
    n.pop = { anchor: 0, w: 0, h: 0 };
  },
  prop(h, n, p, v) {
    if (p === P.Popover.Anchor) n.pop.anchor = v;
    if (p === P.Popover.Width) n.pop.w = v;
    if (p === P.Popover.Height) n.pop.h = v;
    if (n.shown) h.nav.placePopover(n);
  },
  frame() { return true; },
  destroy(h, n) {
    if (n.shown) {
      n.shown = false;
      h.nav.dialogs = h.nav.dialogs.filter((x) => x !== n);
      n.dialog.hidePopover();
      n.dialog.remove();
      h.nav.updateGuard();
    }
    return true;
  },
  measure() { return [0, 0]; },
};

/**
 * decodeWindowConfig reads a window's options (ops.WindowConfig): the
 * Window kind's Config prop, the root's WindowOptions command.
 */
export function decodeWindowConfig(b) {
  const c = { width: 0, height: 0, minWidth: 0, minHeight: 0, maxWidth: 0, maxHeight: 0, x: 0, y: 0, flags: 0, titleBar: 0, background: 0, parent: 0, stateKey: "", title: "" };
  const r = new Reader(b);
  if (b.length < 32) {
    if (b.length >= 16) {
      c.width = r.f32(); c.height = r.f32(); c.minWidth = r.f32(); c.minHeight = r.f32();
      c.title = new TextDecoder().decode(b.subarray(16));
    }
    return c;
  }
  c.width = r.f32(); c.height = r.f32(); c.minWidth = r.f32(); c.minHeight = r.f32();
  c.maxWidth = r.f32(); c.maxHeight = r.f32(); c.x = r.f32(); c.y = r.f32();
  if (b.length < 32 + 4 + 1 + 8 + 4 + 4) return c;
  c.flags = r.u32(); c.titleBar = r.u8(); c.background = r.u64(); c.parent = r.u32();
  const n = r.u32();
  if (r.p + n > b.length) return c;
  c.stateKey = new TextDecoder().decode(b.subarray(r.p, r.p + n));
  c.title = new TextDecoder().decode(b.subarray(r.p + n));
  return c;
}

/**
 * decodeFlyout reads what a flyout hangs from (ops.Flyout): the Window
 * kind's Flyout prop, u32 tray icon (0: none), f32 x, y, width, height (a
 * rectangle of its parent's content), u8 Placement, f32 gap. Args cut
 * short read as a point at the parent's top left, below it.
 */
export function decodeFlyout(b) {
  const f = { tray: 0, x: 0, y: 0, width: 0, height: 0, placement: 0, gap: 0 };
  if (b.length < 25) return f;
  const r = new Reader(b);
  f.tray = r.u32();
  f.x = r.f32(); f.y = r.f32(); f.width = r.f32(); f.height = r.f32();
  f.placement = r.u8();
  f.gap = r.f32();
  return f;
}

/** A Window's title as its bar shows it: a * first while edited. */
function windowTitle(n) {
  return (n.edited ? "*" : "") + (n.title || "");
}

const windowKind = {
  create(h, n) {
    own(n, div("asuka-window-content"));
    n.win = {};
    n.title = "";
  },
  prop(h, n, p, v) {
    switch (p) {
      case P.Window.Title:
        n.title = v;
        if (n.winTitle) n.winTitle.textContent = windowTitle(n);
        else if (n.dialog) n.dialog.setAttribute("aria-label", v);
        break;
      case P.Window.Flyout:
        // Placed again against its new anchor (a shown window that isn't
        // a flyout doesn't become one).
        if (n.shown && !n.win.want) break;
        n.win.flyout = decodeFlyout(v);
        if (n.shown) h.nav.sizeDialog(n);
        break;
      // A document's: a * before its title while it has unsaved changes.
      case P.Window.Edited: n.edited = !!v; if (n.winTitle) n.winTitle.textContent = windowTitle(n); break;
      case P.Window.Config: {
        const c = decodeWindowConfig(v);
        n.win.cfg = c;
        n.win.width = c.width; n.win.height = c.height;
        n.win.minWidth = c.minWidth; n.win.minHeight = c.minHeight;
        break;
      }
    }
  },
  frame() { return true; },
  destroy(h, n) {
    if (n.shown) {
      n.shown = false;
      h.windows.save(n);
      if (document.fullscreenElement === n.dialog) document.exitFullscreen().catch(() => {});
      h.nav.dialogs = h.nav.dialogs.filter((x) => x !== n);
      n.dialog.remove();
      n.backdrop?.remove();
      h.nav.updateGuard();
    }
    return true;
  },
  measure() { return [0, 0]; },
};

const accessory = {
  create(h, n) {
    own(n, div("asuka-accessory"));
  },
  prop(h, n, p, v) {
    if (p === P.Accessory.Width) n.el.style.width = v + "px";
    if (p === P.Accessory.Height) n.el.style.height = v + "px";
  },
  frame() { return true; },
  measure() { return [0, 0]; },
};

const split = {
  create(h, n) {
    const el = own(n, div("asuka-split"));
    const sidebar = div("asuka-sidebar");
    sidebar.setAttribute("role", "navigation");
    const head = div("asuka-sidebar-title");
    const list = div("asuka-sidebar-list");
    sidebar.append(head, list);
    const scrim = div("asuka-scrim");
    scrim.addEventListener("click", () => h.nav.closeDrawer(n));
    el.append(sidebar, scrim);
    n.split = { sidebar, head, list, scrim, sections: [], selected: -1, beside: null };
  },
  prop(h, n, p, v) {
    const s = n.split;
    if (p === P.Split.Items) {
      const old = s.sections;
      s.sections = decodeSidebar(v);
      // As many sections and items: the rows change in place, keeping
      // the focus and the scroll.
      if (s.rows && sameShape(old, s.sections) && updateSidebar(h, n, old)) return;
      renderSidebar(h, n);
    }
    if (p === P.Split.Selected) {
      s.selected = v;
      showSidebarSelection(n);
    }
    if (p === P.Split.Title) { n.title = v; s.head.textContent = v; s.head.hidden = !v; }
  },
  insert(h, p, c, i) {
    p.el.insertBefore(c.el, p.split.sidebar);
    h.nav.layoutSplit(p);
    if (c.kind === Kind.Stack) h.nav.updateHeader(c);
    return true;
  },
  frame(h, n, x, y, w, hh) {
    h.place(n, x, y, w, hh);
    h.nav.layoutSplit(n);
    return true;
  },
  measure() { return [0, 0]; },
};

function renderSidebar(h, n) {
  const s = n.split;
  s.list.textContent = "";
  s.rows = []; // per section, its title (or null) and its items' buttons
  let index = 0;
  for (const sec of s.sections) {
    const row = { head: null, items: [] };
    s.rows.push(row);
    if (sec.title) {
      const t = div("asuka-sidebar-section");
      t.textContent = sec.title;
      s.list.appendChild(t);
      row.head = t;
    }
    for (const it of sec.items) {
      const i = index++;
      const b = document.createElement("button");
      b.type = "button";
      b.className = "asuka-sidebar-item asuka-control";
      b.setAttribute("aria-current", String(i === s.selected));
      fillSidebarItem(h, b, it);
      b.addEventListener("click", () => {
        h.nav.closeDrawer(n);
        if (i === s.selected) return;
        s.selected = i;
        showSidebarSelection(n);
        h.emit(n, Event.Selected, (id) => Events.selected(id, i));
      });
      s.list.appendChild(b);
      row.items.push(b);
    }
  }
}

/** fillSidebarItem shows a destination in its row: its symbol, its title and its badge, at the trailing end. */
function fillSidebarItem(h, b, it) {
  b.textContent = "";
  if (it.icon) { const sym = symbolSVG(it.icon, h.rtl); if (sym) b.appendChild(sym); }
  const t = document.createElement("span");
  t.className = "asuka-sidebar-label";
  t.textContent = it.title;
  b.appendChild(t);
  h.nav.showBadge(b, it.title, it.badge, "asuka-sidebar-badge");
}

/** updateSidebar changes the rows whose destinations changed, in place; false if a section's title came or went (the list is made again). */
function updateSidebar(h, n, old) {
  const s = n.split;
  for (let k = 0; k < s.sections.length; k++) {
    const sec = s.sections[k], was = old[k], row = s.rows[k];
    if (!!sec.title !== !!was.title) return false;
    if (row.head && sec.title !== was.title) row.head.textContent = sec.title;
    sec.items.forEach((it, j) => {
      const w = was.items[j], b = row.items[j];
      if (it.title === w.title && it.icon === w.icon) {
        if (it.badge !== w.badge) h.nav.showBadge(b, it.title, it.badge, "asuka-sidebar-badge");
      } else {
        fillSidebarItem(h, b, it);
      }
    });
  }
  return true;
}

function showSidebarSelection(n) {
  const s = n.split;
  let i = 0;
  for (const row of s.rows || []) for (const b of row.items) b.setAttribute("aria-current", String(i++ === s.selected));
}

export const navKinds = {
  [Kind.Stack]: stack,
  [Kind.Screen]: screen,
  [Kind.Tabs]: tabs,
  [Kind.Sheet]: sheet,
  [Kind.Alert]: alert,
  [Kind.Popover]: popover,
  [Kind.Window]: windowKind,
  [Kind.Accessory]: accessory,
  [Kind.Split]: split,
  [Kind.Snackbar]: snackbarKind,
};

/** sharedIn is the element under el (a screen's) of the view whose shared key (Match: motion.js marks it) is key, or null: a List's rows too. */
function sharedIn(el, key) {
  return el.querySelector(`[data-asuka-shared="${CSS.escape(key)}"]`);
}

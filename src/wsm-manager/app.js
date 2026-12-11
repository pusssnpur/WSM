"use strict";
// WSM library. Talks to wsmd on 127.0.0.1:17421. Never shows virtualization vocabulary to the user.
const API = location.origin.startsWith("http") ? location.origin : "http://127.0.0.1:17421";
const $ = (id) => document.getElementById(id);
const reduceMotion = matchMedia("(prefers-reduced-motion: reduce)").matches;
const SYSTEM_APPS = [
  { id: "com.apple.finder", name: "Finder", path: "/System/Library/CoreServices/Finder.app" },
  { id: "com.apple.systempreferences", name: "System Settings", path: "/System/Applications/System Settings.app" },
  { id: "com.apple.Console", name: "Console", path: "/System/Applications/Utilities/Console.app" },
  { id: "com.apple.DiskUtility", name: "Disk Utility", path: "/System/Applications/Utilities/Disk Utility.app" },
  { id: "com.apple.MobileSMS", name: "Messages", path: "/System/Applications/Messages.app" },
  { id: "com.apple.FaceTime", name: "FaceTime", path: "/System/Applications/FaceTime.app" },
  { id: "com.apple.Terminal", name: "Terminal", path: "/System/Applications/Utilities/Terminal.app" },
  { id: "com.apple.ActivityMonitor", name: "Activity Monitor", path: "/System/Applications/Utilities/Activity Monitor.app" },
  { id: "com.apple.calculator", name: "Calculator", path: "/System/Applications/Calculator.app" },
  { id: "com.apple.iCal", name: "Calendar", path: "/System/Applications/Calendar.app" },
  { id: "com.apple.Notes", name: "Notes", path: "/System/Applications/Notes.app" },
  { id: "com.apple.reminders", name: "Reminders", path: "/System/Applications/Reminders.app" },
  { id: "com.apple.Preview", name: "Preview", path: "/System/Applications/Preview.app" },
  { id: "com.apple.Photos", name: "Photos", path: "/System/Applications/Photos.app" },
  { id: "com.apple.Music", name: "Music", path: "/System/Applications/Music.app" },
  { id: "com.apple.mail", name: "Mail", path: "/System/Applications/Mail.app" },
  { id: "com.apple.Maps", name: "Maps", path: "/System/Applications/Maps.app" },
  { id: "com.apple.weather", name: "Weather", path: "/System/Applications/Weather.app" },
  { id: "com.apple.clock", name: "Clock", path: "/System/Applications/Clock.app" },
  { id: "com.apple.AddressBook", name: "Contacts", path: "/System/Applications/Contacts.app" },
  { id: "com.apple.QuickTimePlayerX", name: "QuickTime Player", path: "/System/Applications/QuickTime Player.app" },
  { id: "com.apple.shortcuts", name: "Shortcuts", path: "/System/Applications/Shortcuts.app" },
  { id: "com.apple.freeform", name: "Freeform", path: "/System/Applications/Freeform.app" },
  { id: "com.apple.Stickies", name: "Stickies", path: "/System/Applications/Stickies.app" },
  { id: "com.apple.FontBook", name: "Font Book", path: "/System/Applications/Font Book.app" },
  { id: "com.apple.ScriptEditor2", name: "Script Editor", path: "/System/Applications/Utilities/Script Editor.app" },
  { id: "com.apple.SystemProfiler", name: "System Information", path: "/System/Applications/Utilities/System Information.app" },
  { id: "com.apple.screenshot.launcher", name: "Screenshot", path: "/System/Applications/Utilities/Screenshot.app" },
  { id: "com.apple.Automator", name: "Automator", path: "/System/Applications/Automator.app" },
  { id: "com.apple.podcasts", name: "Podcasts", path: "/System/Applications/Podcasts.app" },
  { id: "com.apple.TV", name: "TV", path: "/System/Applications/TV.app" },
  { id: "com.apple.iBooksX", name: "Books", path: "/System/Applications/Books.app" },
  { id: "com.apple.Passwords", name: "Passwords", path: "/System/Applications/Passwords.app" },
  { id: "com.apple.PhotoBooth", name: "Photo Booth", path: "/System/Applications/Photo Booth.app" },
  { id: "com.apple.VoiceMemos", name: "Voice Memos", path: "/System/Applications/VoiceMemos.app" },
  { id: "com.apple.stocks", name: "Stocks", path: "/System/Applications/Stocks.app" },
  { id: "com.apple.Chess", name: "Chess", path: "/System/Applications/Chess.app" },
  { id: "com.apple.Dictionary", name: "Dictionary", path: "/System/Applications/Dictionary.app" },
];
const SYSTEM_APP_IDS = new Set(SYSTEM_APPS.map((app) => app.id));

const state = {
  apps: [], runtime: "unknown", setup: null, busy: new Set(), running: new Set(),
  menuFor: null, install: null, lastJobSeen: 0, justInstalled: new Set(), glow: new Map(),
};

async function api(path, opts = {}) {
  const r = await fetch(API + path, opts);
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = { raw: text }; }
  if (!r.ok && body && body.ok === undefined) body.ok = false;
  return body;
}

// ---------- status pill ----------
const RUNTIME_COPY = {
  ready:             { tone: "ready", text: "Ready" },
  waiting_for_guest: { tone: "busy",  text: "Waking up…" },
  setup_attention:  { tone: "bad",   text: "macOS setup needs attention · save a diagnostic report in Settings" },
  booting:           { tone: "busy",  text: "Waking up…" },
  starting:          { tone: "busy",  text: "Waking up…" },
  stopping:          { tone: "busy",  text: "Going to sleep…" },
  paused:            { tone: "idle",  text: "Resting · apps open in a few seconds" },
  stopped:           { tone: "idle",  text: "Asleep · opening an app wakes it" },
  crashed:           { tone: "bad",   text: "The runtime stopped unexpectedly.", action: ["Restart", restartRuntime] },
  not_installed:     { tone: "bad",   text: "The macOS runtime isn't installed yet.", action: ["Set up now", () => (location.href = "/setup")] },
};

function renderStatus() {
  let s = RUNTIME_COPY[state.runtime] || { tone: "idle", text: "Checking the runtime…" };
  if (state.setup && state.setup.running) s = { tone: "busy", text: state.setup.state === "downloading" ? "Downloading macOS…" : `Installing the runtime · ${Math.round(state.setup.percent || 0)}%` };
  if (state.runtime === "ready" && state.running.size) s = { tone: "ready", text: `Ready · ${state.running.size} open` };
  const pill = $("status");
  pill.dataset.tone = s.tone;
  if ($("status-text").textContent !== s.text) $("status-text").textContent = s.text;
  const a = $("status-action");
  if (s.action) { a.hidden = false; a.textContent = s.action[0]; a.onclick = s.action[1]; } else a.hidden = true;

  $("rt-state").textContent = s.text;
  const awake = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"].includes(state.runtime);
  $("rt-toggle").textContent = awake ? "Sleep" : "Wake";
}

// ---------- icons: each tile glows in its icon's own colour ----------
function sampleGlow(img, id) {
  if (state.glow.has(id)) return state.glow.get(id);
  try {
    const c = document.createElement("canvas"); c.width = c.height = 24;
    const g = c.getContext("2d", { willReadFrequently: true });
    g.drawImage(img, 0, 0, 24, 24);
    const d = g.getImageData(0, 0, 24, 24).data;
    let r = 0, gg = 0, b = 0, n = 0;
    for (let i = 0; i < d.length; i += 4) {
      const a = d[i + 3], mx = Math.max(d[i], d[i + 1], d[i + 2]), mn = Math.min(d[i], d[i + 1], d[i + 2]);
      if (a < 200 || mx - mn < 30) continue;          // skip transparent and grey pixels
      r += d[i]; gg += d[i + 1]; b += d[i + 2]; n++;
    }
    const v = n ? `${(r / n) | 0}, ${(gg / n) | 0}, ${(b / n) | 0}` : "80, 120, 255";
    state.glow.set(id, v);
    return v;
  } catch { return "80, 120, 255"; }
}

function attachTilt(tile) {
  if (reduceMotion) return;
  const icon = tile.querySelector(".tile-icon");
  tile.addEventListener("pointermove", (e) => {
    const r = tile.getBoundingClientRect();
    const x = (e.clientX - r.left) / r.width - 0.5, y = (e.clientY - r.top) / r.height - 0.5;
    tile.style.setProperty("--ry", `${(x * 16).toFixed(1)}deg`);
    tile.style.setProperty("--rx", `${(-y * 16).toFixed(1)}deg`);
  });
  tile.addEventListener("pointerleave", () => { tile.style.setProperty("--rx", "0deg"); tile.style.setProperty("--ry", "0deg"); });
  icon.addEventListener("transitionend", () => {});
}

// ---------- shelf ----------
function initials(name) { return (name || "?").trim().charAt(0).toUpperCase(); }

function makeTile(app, i, firstPaint) {
  const node = $("tile-tpl").content.firstElementChild.cloneNode(true);
  node.dataset.id = app.id;
  if (firstPaint) node.style.setProperty("--i", i); else node.style.animation = "none";
  node.querySelector(".tile-name").textContent = app.name;
  node.title = `${app.name} ${app.version || ""}`.trim();
  const img = node.querySelector("img");
  img.crossOrigin = "anonymous";
  img.src = `${API}/api/apps/icon?id=${encodeURIComponent(app.id)}`;
  img.onload = () => {
    img.hidden = false;
    node.querySelector(".fallback-icon")?.remove();
    delete node.dataset.iconRetry;
    node.style.setProperty("--glow", sampleGlow(img, app.id));
  };
  img.onerror = () => {
    if (node.querySelector(".fallback-icon")) return;
    const f = document.createElement("span");
    f.className = "fallback-icon"; f.textContent = initials(app.name);
    img.hidden = true; img.after(f);
    node.dataset.iconRetry = String(Date.now() + 30000);
  };
  if (state.glow.has(app.id)) node.style.setProperty("--glow", state.glow.get(app.id));
  if (state.justInstalled.has(app.id)) { node.classList.add("pop"); state.justInstalled.delete(app.id); }
  node.addEventListener("click", () => app.builtin ? addBuiltin(app) : openApp(app));
  node.addEventListener("contextmenu", (e) => { e.preventDefault(); if (!app.builtin) showMenu(e.clientX, e.clientY, app); });
  attachTilt(node);
  return node;
}

function syncTileState(node, app) {
  if (node.dataset.iconRetry && Date.now() >= Number(node.dataset.iconRetry)) {
    node.dataset.iconRetry = String(Date.now() + 30000);
    node.querySelector("img").src = `${API}/api/apps/icon?id=${encodeURIComponent(app.id)}&t=${Date.now()}`;
  }
  const busy = state.busy.has(app.id);
  const running = state.running.has(app.name);
  node.toggleAttribute("data-busy", busy);
  node.toggleAttribute("data-running", running && !busy);
  const note = busy ? "Opening…" : running ? "Open" : app.requires_arm64_translation ? "Apple silicon only" : "";
  const el = node.querySelector(".tile-note");
  if (el.textContent !== note) el.textContent = note;
}

function installTile(job) {
  let node = document.querySelector(".tile.installing");
  if (!node) {
    node = document.createElement("div");
    node.className = "tile installing";
    node.innerHTML = `<span class="tile-icon"><span class="ring-box"><span class="ring"></span></span></span>
                      <span class="tile-name"></span><span class="tile-note"></span>`;
    $("shelf").appendChild(node);
  }
  node.style.setProperty("--p", job.percent || 0);
  node.querySelector(".tile-name").textContent = (job.file || "App").replace(/\.(dmg|pkg|mpkg|zip|tgz|tar|gz|app)$/i, "");
  node.querySelector(".tile-note").textContent = job.stage || "Installing…";
}

function renderApps() {
  const shelf = $("shelf");
  const installing = state.install && state.install.running;
  // The shelf also contains the built-in app suggestions and Add app on a fresh install.
  $("empty").hidden = true;
  shelf.hidden = false;
  $("count").hidden = state.apps.length === 0;
  $("count").textContent = state.apps.length;

  // Keyed update: tiles stay put (no re-entrance animation) when only their state changes.
  const firstPaint = !shelf.dataset.painted; shelf.dataset.painted = "1";
  const libraryApps = state.apps.filter((app) => !SYSTEM_APP_IDS.has(app.id));
  const keep = new Set(libraryApps.map((a) => a.id));
  shelf.querySelectorAll(".tile[data-id]").forEach((n) => { if (!keep.has(n.dataset.id)) n.remove(); });
  libraryApps.forEach((app, i) => {
    let node = shelf.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (!node) {
      node = makeTile(app, i, firstPaint);
      const inst = shelf.querySelector(".tile.installing");
      shelf.insertBefore(node, inst);
    }
    syncTileState(node, app);
  });
  renderSystemApps(shelf);
  if (installing) installTile(state.install);
  else shelf.querySelector(".tile.installing")?.remove();

  // Apps that come with macOS, offered until they're in the library.
  const tail = [];
  for (const b of BUILTIN_APPS) {
    let s = shelf.querySelector(`.suggest-tile[data-builtin="${b.id}"]`);
    const show = !state.apps.some((a) => a.id === b.id) && !(installing && state.install.file === b.path.split("/").pop());
    if (!show) { s?.remove(); continue; }
    if (!s) {
      s = document.createElement("button");
      s.className = "tile suggest-tile";
      s.dataset.builtin = b.id;
      s.innerHTML = `<span class="tile-icon">${b.icon}</span><span class="tile-name"></span><span class="tile-note">Built into macOS · Add</span>`;
      s.querySelector(".tile-name").textContent = b.name;
      s.title = `Add ${b.name} to your apps`;
      s.onclick = () => addBuiltin(b);
    }
    tail.push(s);
  }

  // A dashed "Add app" tile always closes the shelf.
  let add = shelf.querySelector(".add-tile");
  if (!add) {
    add = document.createElement("button");
    add.className = "tile add-tile";
    add.style.setProperty("--i", state.apps.length);
    add.innerHTML = `<span class="tile-icon"><span class="add-box"><svg viewBox="0 0 24 24"><path d="M12 5v14M5 12h14"/></svg></span></span>
                     <span class="tile-name">Add app</span><span class="tile-note">or drop a file</span>`;
    add.onclick = addApp;
  }
  tail.push(add);
  // Move a tail tile only when it is out of place: re-inserting a node that is already there restarts
  // its entrance animation, and the library re-renders every 2.5 s (#203).
  let anchor = null;
  for (let k = tail.length - 1; k >= 0; k--) {
    const n = tail[k];
    if (n.parentNode !== shelf || n.nextSibling !== anchor) shelf.insertBefore(n, anchor);
    anchor = n;
  }
}

function renderSystemApps(shelf) {
  let folder = shelf.querySelector(".system-folder");
  if (!folder) {
    folder = document.createElement("button");
    folder.className = "tile system-folder";
    folder.setAttribute("aria-haspopup", "dialog");
    folder.innerHTML = `<span class="tile-icon"><span class="folder-preview"></span></span><span class="tile-name">System Apps</span><span class="tile-note">${SYSTEM_APPS.length} apps</span>`;
    for (const app of SYSTEM_APPS.slice(0, 4)) {
      const mini = document.createElement("span");
      mini.className = "folder-mini";
      const img = document.createElement("img"), fallback = document.createElement("span");
      img.alt = ""; fallback.textContent = initials(app.name);
      img.onload = () => { img.hidden = false; fallback.hidden = true; };
      img.onerror = () => { img.hidden = true; fallback.hidden = false; };
      img.src = `${API}/api/apps/icon?id=${encodeURIComponent(app.id)}`;
      mini.dataset.id = app.id; mini.append(img, fallback);
      folder.querySelector(".folder-preview").appendChild(mini);
    }
    folder.onclick = () => $("system-apps").showModal();
    attachTilt(folder);
    shelf.appendChild(folder);
  }
  for (const app of SYSTEM_APPS) {
    const registered = state.apps.find((entry) => entry.id === app.id);
    const visible = registered || { ...app, builtin: true };
    let tile = $("system-apps-grid").querySelector(`.tile[data-id="${app.id}"]`);
    // Replace the initial shortcut once its real icon and launch entry arrive.
    if (tile && tile.dataset.registered !== String(!!registered)) { tile.remove(); tile = null; }
    if (!tile) {
      tile = makeTile(visible, 0, false);
      tile.dataset.registered = String(!!registered);
      $("system-apps-grid").appendChild(tile);
    }
    syncTileState(tile, visible);
    const mini = folder.querySelector(`.folder-mini[data-id="${app.id}"]`);
    if (registered && mini && !mini.dataset.registered) {   // only the first four have a preview
      mini.dataset.registered = "1";
      mini.querySelector("img").src = `${API}/api/apps/icon?id=${encodeURIComponent(app.id)}&ready=1`;
    }
  }
}

async function openApp(app) {
  if (state.busy.has(app.id)) return;
  state.busy.add(app.id); renderApps();
  try {
    const r = await api("/api/apps/launch", { method: "POST", body: app.id });
    if (r.ok === false) toast(r.error || `${app.name} couldn't open.`, "bad");
    else if (r.hint) toast(r.hint);
  } catch { toast("WSM's background service isn't responding. Close and reopen WSM.", "bad"); }
  // Keep bouncing until its window shows up (or give up after a while).
  const t0 = Date.now();
  let checked = false;
  const wait = setInterval(async () => {
    if (state.running.has(app.name)) { clearInterval(wait); state.busy.delete(app.id); renderApps(); return; }
    // No window after a while: ask macOS why instead of bouncing in silence (#155).
    if (!checked && Date.now() - t0 > 20000) {
      checked = true;
      try {
        const c = await api("/api/apps/check", { method: "POST", body: app.id });
        if (state.running.has(app.name)) return;
        if (c.ok && c.reason && c.reason !== "running") {
          clearInterval(wait); state.busy.delete(app.id); renderApps();
          toast(c.message || `${app.name} didn't open.`, "bad");
          return;
        }
        if (c.ok && c.message) toast(c.message);
      } catch {}
    }
    if (Date.now() - t0 > 45000) { clearInterval(wait); state.busy.delete(app.id); renderApps(); }
  }, 400);
}

// ---------- installing ----------
async function addApp() {
  const pick = await api("/api/dialog/pick-app", { method: "POST" });
  if (!pick.ok) return;
  installFile(pick.path);
}

const BUILTIN_APPS = [
  {
    id: "com.apple.Safari", name: "Safari", path: "/Applications/Safari.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="sf-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1ec8ff"/><stop offset="1" stop-color="#1a6dff"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="#fff"/>
      <circle cx="32" cy="32" r="22" fill="url(#sf-g)"/>
      <path d="M44 20 L35 35 L29 29 Z" fill="#ff3b30"/><path d="M20 44 L29 29 L35 35 Z" fill="#fff"/>
    </svg>`,
  },
  {
    // Sign in with an Apple ID there; apps downloaded from it join this library by themselves.
    id: "com.apple.AppStore", name: "App Store", path: "/System/Applications/App Store.app",
    icon: `<svg class="builtin-icon" viewBox="0 0 64 64" aria-hidden="true">
      <defs><linearGradient id="as-g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#1dc0fb"/><stop offset="1" stop-color="#1a74f0"/></linearGradient></defs>
      <rect x="4" y="4" width="56" height="56" rx="14" fill="url(#as-g)"/>
      <g stroke="#fff" stroke-width="4.5" stroke-linecap="round" fill="none">
        <path d="M27 17 L42 43"/><path d="M37 17 L22 43"/><path d="M17 38 H47"/>
      </g>
    </svg>`,
  },
];

async function addBuiltin(b) {
  if (state.install && state.install.running) { toast("Another app is being added. One moment."); return; }
  let r;
  try { r = await api("/api/apps/add-builtin", { method: "POST", body: b.path }); }
  catch { toast("WSM's background service isn't responding. Close and reopen WSM.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't add ${b.name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 5, stage: "Getting ready", file: b.path.split("/").pop() };
  renderApps();
  pollInstall();
}

async function installFile(path) {
  const name = path.split(/[\\/]/).pop();
  let r;
  try { r = await api("/api/apps/install", { method: "POST", body: path }); }
  catch { toast("WSM's background service isn't responding. Close and reopen WSM.", "bad"); return; }
  if (!r.ok) { toast(r.error || `Couldn't install ${name}.`, "bad"); return; }
  state.install = { running: true, job: r.job, percent: 2, stage: "Getting ready", file: name };
  renderApps();
  pollInstall();
}

// Installs can also start from File Explorer, so the library always watches for them.
let installTimer;
async function pollInstall() {
  clearTimeout(installTimer);
  let s;
  try { s = await api("/api/apps/install/status"); } catch { s = null; }
  if (s && s.job) {
    const wasRunning = state.install && state.install.running;
    if (s.running) { state.install = s; renderApps(); }
    else if (s.done && s.job !== state.lastJobSeen && (wasRunning || state.lastJobSeen)) {
      state.install = null;
      if (s.ok) {
        s.apps.forEach((a) => { state.justInstalled.add(a.id); });
        const names = s.apps.map((a) => a.name).join(", ");
        if (s.opens === false) {
          // Picked up by itself (an App Store download): it's in the library and Start menu now.
          toast(`${names} was added to your apps.`, "ok");
        } else {
          toast(`${names} is installed and opening.`, "ok");
          s.apps.forEach((a) => state.busy.add(a.id));
          setTimeout(() => s.apps.forEach((a) => { state.busy.delete(a.id); renderApps(); }), 8000);
        }
      } else toast(s.error || "Couldn't install the app.", "bad");
      await refreshApps();
    }
    if (s.done) state.lastJobSeen = s.job;
  } else if (s && !state.lastJobSeen) state.lastJobSeen = -1;
  installTimer = setTimeout(pollInstall, state.install && state.install.running ? 500 : 2000);
}

// Drop a Mac app anywhere on the window to install it. The page can't see file paths, so it
// hands the files to WSM's window, which posts the real path back.
window.chrome?.webview?.addEventListener("message", (e) => {
  if (e.data?.installPath) installFile(e.data.installPath);
  if (e.data?.type !== "runtimePassword") return;
  const message = $("password-message");
  if (e.data.action === "capabilities") {
    $("macos-account-settings").hidden = !e.data.ok;
  } else if (e.data.action === "get") {
    if (!$("settings").classList.contains("open")) return;
    if (e.data.ok) {
      $("runtime-password").value = e.data.password;
      $("runtime-password").type = "text";
      $("show-runtime-password").textContent = "Hide";
      message.textContent = "";
    } else message.textContent = e.data.message || "Password is unavailable.";
  } else if (e.data.action === "set") {
    $("save-runtime-password").disabled = false;
    message.textContent = e.data.ok ? "Password updated." : (e.data.message || "Password could not be changed.");
    if (e.data.ok) {
      $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
      $("password-change-form").hidden = true;
      $("runtime-password").value = ""; $("runtime-password").type = "password";
      $("show-runtime-password").textContent = "Show";
    }
  }
});
window.chrome?.webview?.postMessage("runtime-password:capabilities");
let dragDepth = 0;
document.addEventListener("dragenter", (e) => { e.preventDefault(); dragDepth++; document.body.classList.add("dropping"); });
document.addEventListener("dragover", (e) => e.preventDefault());
document.addEventListener("dragleave", () => { if (--dragDepth <= 0) { dragDepth = 0; document.body.classList.remove("dropping"); } });
document.addEventListener("drop", (e) => {
  e.preventDefault();
  dragDepth = 0;
  document.body.classList.remove("dropping");
  const files = e.dataTransfer?.files;
  if (files?.length && window.chrome?.webview?.postMessageWithAdditionalObjects)
    window.chrome.webview.postMessageWithAdditionalObjects("install", files);
  else if (files?.length) toast("Drop files on the WSM window to install them.");
});

// ---------- context menu ----------
function showMenu(x, y, app) {
  const m = $("menu");
  state.menuFor = app;
  m.hidden = false;
  m.style.left = Math.min(x, innerWidth - m.offsetWidth - 8) + "px";
  m.style.top = Math.min(y, innerHeight - m.offsetHeight - 8) + "px";
  m.querySelector("button").focus();
}
function hideMenu() { $("menu").hidden = true; state.menuFor = null; }
$("menu").addEventListener("click", async (e) => {
  const act = e.target.closest("button")?.dataset.act, app = state.menuFor;
  hideMenu();
  if (!app) return;
  if (act === "open") openApp(app);
  if (act === "remove") {
    const tile = document.querySelector(`.tile[data-id="${CSS.escape(app.id)}"]`);
    if (tile && !reduceMotion) {
      tile.animate([{ opacity: 1, transform: "scale(1)" }, { opacity: 0, transform: "scale(.6)", filter: "blur(4px)" }],
                   { duration: 320, easing: "cubic-bezier(.2,.8,.2,1)", fill: "forwards" });
      await new Promise((r) => setTimeout(r, 300));
    }
    await api("/api/apps/remove", { method: "POST", body: app.id });
    toast(`Uninstalled ${app.name}.`);
    refreshApps();
  }
});
document.addEventListener("click", (e) => { if (!$("menu").contains(e.target)) hideMenu(); });

// ---------- settings ----------
function setSettings(open) {
  $("settings").classList.toggle("open", open);
  $("settings").setAttribute("aria-hidden", String(!open));
  $("scrim").hidden = !open;
  requestAnimationFrame(() => $("scrim").classList.toggle("show", open));
  if (open) { $("close-settings").focus(); refreshAutoStart(); refreshUsbDevices(); refreshResources().then(refreshDisplay); refreshGraphics(); refreshAudio(); refreshUpdate(); refreshIdleShutdown(); refreshStartMenuFolder(); refreshUiScale(); }
  else {
    $("runtime-password").value = ""; $("runtime-password").type = "password";
    $("show-runtime-password").textContent = "Show";
    $("new-runtime-password").value = ""; $("confirm-runtime-password").value = "";
    $("password-change-form").hidden = true; $("password-message").textContent = "";
  }
}
$("open-settings").onclick = () => setSettings(true);
$("close-settings").onclick = () => setSettings(false);
$("scrim").onclick = () => setSettings(false);
document.addEventListener("keydown", (e) => { if (e.key === "Escape") { hideMenu(); setSettings(false); } });

async function restartRuntime() {
  await api("/api/vm/start", { method: "POST" });
  refreshRuntime();
}
$("rt-toggle").onclick = async () => {
  const awake = ["ready", "waiting_for_guest", "setup_attention", "booting", "starting"].includes(state.runtime);
  await api(awake ? "/api/vm/sleep" : "/api/vm/start", { method: "POST" });
  refreshRuntime();
};
$("rt-stop").onclick = async () => {
  if (!confirm("Shut down macOS? Open Mac apps will close.")) return;
  const r = await api("/api/vm/stop", { method: "POST" });
  if (!r.ok) toast(r.error || "Couldn't shut down the runtime.", "bad");
  refreshRuntime();
};
// ---------- runtime resources (memory, CPU cores) ----------
let resourcesLoaded = null;
async function refreshResources() {
  let r;
  try { r = await api("/api/settings/resources"); } catch { return; }
  if (!r || !r.cpus) { $("resources-row").hidden = true; return; }
  resourcesLoaded = r;
  const mem = $("res-memory"), cpu = $("res-cpus");
  mem.replaceChildren(); cpu.replaceChildren();
  const memChoices = new Set([4096, 5120, 6144, 8192, 10240, 12288, 16384, 20480, 24576, 32768, 49152, 65536, r.memory_mib]);
  [...memChoices].filter((m) => m >= 4096 && (m <= r.max_mib || m === r.memory_mib)).sort((a, b) => a - b).forEach((m) => {
    const o = document.createElement("option"); o.value = m;
    o.textContent = `${(m / 1024).toFixed(m % 1024 ? 1 : 0)} GB` + (m === 5120 ? " (default)" : "");
    mem.appendChild(o);
  });
  const cpuChoices = new Set([2, 4, 6, 8, 10, 12, 14, 16, r.cpus]);
  [...cpuChoices].filter((c) => c >= 2 && (c <= r.max_cpus || c === r.cpus)).sort((a, b) => a - b).forEach((c) => {
    const o = document.createElement("option"); o.value = c;
    o.textContent = `${c}` + (c === 4 ? " (default)" : "");
    cpu.appendChild(o);
  });
  mem.value = String(r.memory_mib); cpu.value = String(r.cpus);
  $("res-apply").disabled = true;
  $("resources-note").textContent = `This PC has ${(r.host_mib / 1024).toFixed(0)} GB of memory and ${r.host_cpus} logical cores. ` +
    "More memory and cores help large apps such as Xcode; macOS uses them only while it runs.";
  $("resources-row").hidden = false;
}
const resourcesChanged = () => {
  if (!resourcesLoaded) return;
  $("res-apply").disabled = Number($("res-memory").value) === resourcesLoaded.memory_mib && Number($("res-cpus").value) === resourcesLoaded.cpus;
};
$("res-memory").onchange = resourcesChanged;
$("res-cpus").onchange = resourcesChanged;
$("res-apply").onclick = async () => {
  const b = $("res-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/resources", { method: "POST", body: `${$("res-cpus").value} ${$("res-memory").value}` }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the runtime's resources.", "bad"); await refreshResources(); return; }
  await refreshResources();
  if (r.restart_needed && confirm("Restart macOS now to use the new resources? Open Mac apps will close.")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting with the new resources.");
  } else if (r.restart_needed) {
    toast("Saved. The new resources apply the next time macOS starts.");
  } else toast("Saved.");
};

// ---------- Mac screen size (#165) ----------
const DISPLAY_SIZES = [
  ["1920x1080", "1920 × 1080 (default)"],
  ["2560x1440", "2560 × 1440"],
  ["3200x1800", "3200 × 1800"],
  ["3840x2160", "3840 × 2160 — sharp (Retina) on 4K screens"],
];
let displayLoaded = null;
async function refreshDisplay() {
  let d;
  try { d = await api("/api/settings/display"); } catch { return; }
  if (!d || !d.resolution || !resourcesLoaded) { $("display-row").hidden = true; return; }
  displayLoaded = d;
  const sel = $("display-size");
  sel.replaceChildren();
  const sizes = DISPLAY_SIZES.some(([v]) => v === d.resolution) ? DISPLAY_SIZES : [[d.resolution, d.resolution.replace("x", " × ")], ...DISPLAY_SIZES];
  sizes.forEach(([v, label]) => { const o = document.createElement("option"); o.value = v; o.textContent = label; sel.appendChild(o); });
  sel.value = d.resolution;
  $("display-apply").disabled = true;
  $("display-note").textContent = "The size of macOS' screen: Mac windows can be at most this big. " +
    (d.host_width ? `This PC's screen is ${d.host_width} × ${d.host_height}. ` : "") +
    "Larger sizes use more of the GPU and CPU while apps are open.";
  $("display-row").hidden = false;
}
$("display-size").onchange = () => { if (displayLoaded) $("display-apply").disabled = $("display-size").value === displayLoaded.resolution; };
$("display-apply").onclick = async () => {
  const b = $("display-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/display", { method: "POST", body: $("display-size").value }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the Mac screen size.", "bad"); await refreshDisplay(); return; }
  await refreshDisplay();
  if (r.restart_needed && confirm("Restart macOS now to use the new screen size? Open Mac apps will close.")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting with the new screen size.");
  } else if (r.restart_needed) {
    toast("Saved. The new screen size applies the next time macOS starts.");
  } else toast("Saved.");
};

// ---------- Graphics: GPU acceleration or compatible (VMware SVGA) ----------
let graphicsLoaded = null;
async function refreshGraphics() {
  let g;
  try { g = await api("/api/settings/graphics"); } catch { return; }
  if (!g || !g.installed) { $("graphics-row").hidden = true; return; }
  graphicsLoaded = g;
  const gpu = g.gpu ? ` on ${g.gpu}` : "";
  const b = $("graphics-toggle");
  let note;
  if (g.mode === "reims-vgpu") {
    note = `GPU acceleration${gpu}.`;
    if (g.macos27) note += " macOS 27 needs it.";
    else note += " If Mac windows stay black, compatible graphics draw them without the GPU (slower, no 3D).";
    if (g.gpu_lost > 0) note += " The GPU stopped drawing today and WSM restarted macOS" +
      (g.macos27 || g.gpu_lost > 1 ? "." : "; if it happens again, WSM switches to compatible graphics.");
    b.textContent = "Use compatible graphics";
    b.hidden = !!g.macos27;
  } else {
    const why = g.fallback && g.fallback.reason === "device-lost" ? " WSM switched to them because the GPU stopped drawing twice."
              : g.fallback && g.fallback.reason === "below-floor" ? " WSM switched to them because this GPU lacks Vulkan features WSM's GPU acceleration needs."
              : "";
    note = "Compatible graphics: every app shows, but without GPU acceleration (slower, no 3D or WebGL)." + why;
    b.textContent = "Use GPU acceleration";
    b.hidden = false;
  }
  $("graphics-note").textContent = note;
  const showHint = !!g.hint && (g.mode !== "reims-vgpu" || g.gpu_lost > 0);
  $("graphics-hint").textContent = g.hint || "";
  $("graphics-hint").hidden = !showHint;
  b.disabled = false;
  $("graphics-row").hidden = false;
}
$("graphics-toggle").onclick = async () => {
  if (!graphicsLoaded) return;
  const want = graphicsLoaded.mode === "reims-vgpu" ? "vmware-svga" : "reims-vgpu";
  const msg = want === "vmware-svga"
    ? "Switch to compatible graphics?\n\nmacOS restarts and open Mac apps close. Apps draw without the GPU: slower, and 3D, maps and WebGL may not show."
    : "Turn GPU acceleration back on?\n\nmacOS restarts and open Mac apps close.";
  if (!confirm(msg)) return;
  const b = $("graphics-toggle"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/graphics", { method: "POST", body: JSON.stringify({ mode: want }) }); }
  catch { r = { ok: false }; }
  if (!r.ok) toast(r.error || "Couldn't change the graphics.", "bad");
  else toast(want === "vmware-svga" ? "Compatible graphics are on." : "GPU acceleration is on.");
  await refreshGraphics();
  refreshRuntime();
};

// ---------- Audio: low-overhead playback, microphone, and live volume/mute ----------
let audioLoaded = null;
async function refreshAudio() {
  let a;
  try { a = await api("/api/settings/audio"); } catch { return; }
  if (!a || !a.installed) { $("audio-row").hidden = true; return; }
  audioLoaded = a;
  $("audio-mode").value = a.mode || "standard";
  $("audio-apply").disabled = true;

  let note;
  if (a.mode === "pro-audio") {
    const dev = a.host_output_device || "Windows audio";
    const rate = a.pro_audio?.sample_rate ? `${(a.pro_audio.sample_rate / 1000).toFixed(a.pro_audio.sample_rate % 1000 ? 1 : 0)} kHz` : "48 kHz";
    const per = a.pro_audio?.actual_period_frames ? `${a.pro_audio.actual_period_frames}-frame` : "128-frame";
    note = `Pro Audio shared memory through ${dev} (${rate}, ${per} buffer${a.pro_audio?.avrt_boosted ? ", real-time priority" : ""}). Select "WSM Pro Audio" in macOS Sound or Logic Pro.`;
  } else if (a.mode === "off") {
    note = "Audio is turned off for minimum overhead. Some web video players need Silent or Speakers to play.";
  } else if (a.mode === "muted") {
    note = "Silent mode: web video keeps playing while Windows audio stays idle.";
  } else if (!a.host_output) {
    note = "No Windows speakers or headphones found. Connect an audio device and restart macOS for sound.";
  } else {
    const rate = a.host_sample_rate ? ` (${(a.host_sample_rate / 1000).toFixed(a.host_sample_rate % 1000 ? 1 : 0)} kHz)` : "";
    const dev = a.host_output_device ? `${a.host_output_device}${rate}` : "Windows speakers";
    if (a.mode === "output-only") {
      note = `Playing through ${dev}. Microphone is off to reduce overhead.`;
    } else {
      note = `Playing through ${dev}.` + (a.host_input ? " Microphone ready." : " No Windows microphone found.");
    }
  }
  $("audio-note").textContent = note;

  const canLive = !!(a.guest_connected && a.mode !== "off" && a.mode !== "muted");
  $("audio-live-line").hidden = !canLive;
  if (canLive) {
    const vol = (typeof a.guest_volume === "number" && a.guest_volume >= 0) ? a.guest_volume : 100;
    $("audio-volume").value = String(vol);
    $("audio-volume-pct").textContent = `${vol}%`;
    const muteBtn = $("audio-mute-toggle");
    muteBtn.setAttribute("aria-pressed", String(!!a.guest_muted));
    muteBtn.textContent = a.guest_muted ? "Unmute" : "Mute";
  }
  $("audio-row").hidden = false;
}
$("audio-mode").onchange = () => {
  if (audioLoaded) $("audio-apply").disabled = $("audio-mode").value === audioLoaded.mode;
};
$("audio-apply").onclick = async () => {
  const b = $("audio-apply"); b.disabled = true;
  let r;
  try { r = await api("/api/settings/audio", { method: "POST", body: $("audio-mode").value }); }
  catch { r = { ok: false }; }
  if (!r.ok) { toast(r.error || "Couldn't change the audio setting.", "bad"); await refreshAudio(); return; }
  await refreshAudio();
  if (r.restart_needed && confirm("Restart macOS now to use the new audio setting? Open Mac apps will close.")) {
    const s = await api("/api/vm/stop", { method: "POST" });
    if (s.ok) await api("/api/vm/start", { method: "POST" });
    refreshRuntime();
    toast("macOS is restarting with the new audio setting.");
  } else if (r.restart_needed) {
    toast("Saved. The new audio setting applies the next time macOS starts.");
  } else toast("Saved.");
};
$("audio-mute-toggle").onclick = async () => {
  const b = $("audio-mute-toggle");
  const wantMute = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/audio/mute", { method: "POST", body: wantMute ? "on" : "off" });
    if (!r.ok) toast(r.error || "Couldn't change mute.", "bad");
    else {
      b.setAttribute("aria-pressed", String(wantMute));
      b.textContent = wantMute ? "Unmute" : "Mute";
    }
  } catch { toast("Couldn't change mute.", "bad"); }
  b.disabled = false;
};
let audioVolTimer = null;
$("audio-volume").oninput = () => {
  const v = $("audio-volume").value;
  $("audio-volume-pct").textContent = `${v}%`;
  clearTimeout(audioVolTimer);
  audioVolTimer = setTimeout(async () => {
    try { await api("/api/audio/volume", { method: "POST", body: String(v) }); } catch {}
  }, 120);
};

// ---------- WSM updates ----------
let updateState = null, updatePoll = null;
async function refreshUpdate() {
  let u;
  try { u = await api("/api/update/status"); } catch { return; }
  updateState = u;
  $("update-current").textContent = u.current || "";
  const b = $("update-action"), note = $("update-note");
  const auto = $("update-auto"); auto.setAttribute("aria-pressed", String(!!u.automatic)); auto.textContent = u.automatic ? "On" : "Off";
  b.disabled = !!(u.checking || u.installing);
  if (u.installing) { note.textContent = `Installing WSM ${u.latest}… WSM closes and opens again.`; b.textContent = "Updating"; }
  else if (u.checking) { note.textContent = "Checking for updates…"; b.textContent = "Checking"; }
  else if (u.available) { note.textContent = `WSM ${u.latest} is available.` + (u.winget ? " It installs through winget." : ""); b.textContent = `Update to ${u.latest}`; }
  else if (u.error) { note.textContent = u.error; b.textContent = "Check now"; }
  else if (u.checked_at) { note.textContent = `Up to date. Last checked ${new Date(u.checked_at * 1000).toLocaleString()}.`; b.textContent = "Check now"; }
  else { note.textContent = "Checks for updates once a day."; b.textContent = "Check now"; }
  clearTimeout(updatePoll);
  if (u.checking && $("settings").classList.contains("open")) updatePoll = setTimeout(refreshUpdate, 1500);
}
$("update-action").onclick = async () => {
  if (updateState?.available) {
    if (!confirm(`Install WSM ${updateState.latest} now? macOS shuts down and WSM closes during the update. Save your work in Mac apps first.`)) return;
    $("update-action").disabled = true;
    const r = await api("/api/update/install", { method: "POST" });
    if (!r.ok) toast(r.error || "The update couldn't be started.", "bad");
    else toast("Installing the update. WSM opens again when it's done.");
  } else {
    await api("/api/update/check", { method: "POST" });
  }
  refreshUpdate();
};
$("update-auto").onclick = async () => {
  const on = $("update-auto").getAttribute("aria-pressed") !== "true";
  const r = await api("/api/update/auto", { method: "POST", body: on ? "on" : "off" });
  if (!r.ok) toast("Couldn't change the update setting.", "bad");
  refreshUpdate();
};

async function refreshUiScale() {
  let r;
  try { r = await api("/api/settings/ui-scale"); } catch { return; }
  $("ui-scale-select").value = r.setting;
  $("ui-scale-note").textContent = "How big Mac apps and their text appear. Auto matches Windows' display scaling" +
    (r.setting === "auto" ? ` (${r.scale}% on this PC).` : ".");
}
$("ui-scale-select").onchange = async () => {
  const sel = $("ui-scale-select");
  sel.disabled = true;
  try {
    const r = await api("/api/settings/ui-scale", { method: "POST", body: sel.value });
    if (!r.ok) toast("Couldn't change the size.", "bad");
  } catch { toast("Couldn't change the size.", "bad"); }
  sel.disabled = false;
  refreshUiScale();
};

async function refreshStartMenuFolder() {
  let r;
  try { r = await api("/api/settings/start-menu-folder"); } catch { return; }
  const b = $("start-menu-folder-toggle");
  b.setAttribute("aria-pressed", String(!!r.enabled)); b.textContent = r.enabled ? "On" : "Off";
}
$("start-menu-folder-toggle").onclick = async () => {
  const b = $("start-menu-folder-toggle"); const on = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/settings/start-menu-folder", { method: "POST", body: on ? "on" : "off" });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
    else toast(on ? "Mac apps are moving to the WSM Apps folder." : "Mac apps are moving back next to Windows apps.");
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false;
  refreshStartMenuFolder();
};
async function refreshIdleShutdown() {
  let r;
  try { r = await api("/api/settings/idle-shutdown"); } catch { return; }
  const b = $("idle-shutdown-toggle");
  b.setAttribute("aria-pressed", String(!!r.enabled)); b.textContent = r.enabled ? "On" : "Off";
  if (r.host_mib && r.host_mib <= 8 * 1024 && !r.enabled)
    $("idle-shutdown-note").textContent = "Recommended on this PC: shut macOS down 10 minutes after the last Mac app closes, instead of pausing it. Gives its memory back to Windows; the next app takes longer to open.";
}
$("idle-shutdown-toggle").onclick = async () => {
  const b = $("idle-shutdown-toggle"); const on = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/settings/idle-shutdown", { method: "POST", body: on ? "on" : "off" });
    if (!r.ok) toast("Couldn't change the setting.", "bad");
  } catch { toast("Couldn't change the setting.", "bad"); }
  b.disabled = false;
  refreshIdleShutdown();
};

async function refreshAutoStart() {
  try {
    const r = await api("/api/settings/auto-start");
    const b = $("auto-start-toggle"); b.setAttribute("aria-pressed", String(!!r.enabled)); b.textContent = r.enabled ? "On" : "Off";
  } catch { toast("Couldn't read startup settings.", "bad"); }
}
$("auto-start-toggle").onclick = async () => {
  const b = $("auto-start-toggle"); const enabled = b.getAttribute("aria-pressed") !== "true";
  b.disabled = true;
  try {
    const r = await api("/api/settings/auto-start", { method: "POST", body: enabled ? "on" : "off" });
    if (!r.ok) toast("Couldn't change startup settings.", "bad");
    await refreshAutoStart();
  } catch { toast("Couldn't change startup settings.", "bad"); }
  finally { b.disabled = false; }
};
async function refreshUsbDevices() {
  const list = $("usb-devices");
  list.textContent = "Looking for Apple USB devices…";
  try {
    const r = await api("/api/usb/devices");
    if (!r.ok) { list.textContent = r.error || "USB support is unavailable."; return; }
    list.replaceChildren();
    if (!r.devices.length) { list.textContent = "No iPhone, iPad or USB Bluetooth adapter found."; return; }
    for (const d of r.devices) {
      const row = document.createElement("div"); row.className = "row";
      const name = document.createElement("span");
      const hex = (n) => (n ?? 0x05ac).toString(16).padStart(4, "0");
      name.textContent = `${d.kind === "bluetooth" ? "Bluetooth adapter" : d.auto ? "iPhone or iPad" : "Apple device"} · ${hex(d.vendor)}:${hex(d.product)}${d.attached ? " · in macOS" : ""}`;
      const button = document.createElement("button"); button.className = "btn";
      button.textContent = d.attached ? "Disconnect" : "Connect";
      button.onclick = async () => {
        button.disabled = true;
        try {
          const result = await api(d.attached ? "/api/usb/detach" : "/api/usb/attach", {
            method: "POST", body: `${d.bus} ${d.address} ${d.product} ${d.vendor ?? 1452}`
          });
          if (!result.ok) toast(result.error || "Couldn't change USB connection.", "bad");
        } catch { toast("Couldn't change USB connection.", "bad"); }
        await refreshUsbDevices();
      };
      row.append(name, button); list.appendChild(row);
    }
  } catch { list.textContent = "Couldn't list USB devices."; }
}
$("usb-refresh").onclick = refreshUsbDevices;
$("open-shared").onclick = async () => {
  const r = await api("/api/fs/open", { method: "POST" });
  if (r.ok === false) toast(r.error || "Couldn't open Finder.", "bad");
};
$("export-report").onclick = async () => {
  const r = await api("/api/diagnostics/export", { method: "POST" });
  toast(r.ok ? `Report saved to ${r.path}` : "Couldn't save the report.", r.ok ? "ok" : "bad");
};
$("show-runtime-password").onclick = () => {
  const input = $("runtime-password");
  if (input.type === "text") { input.value = ""; input.type = "password"; $("show-runtime-password").textContent = "Show"; return; }
  if (!window.chrome?.webview) { $("password-message").textContent = "Open WSM Manager to view the runtime password."; return; }
  window.chrome.webview.postMessage("runtime-password:get");
};
$("change-runtime-password").onclick = () => { $("password-change-form").hidden = !$("password-change-form").hidden; };
$("save-runtime-password").onclick = () => {
  const value = $("new-runtime-password").value;
  const message = $("password-message");
  if (value !== $("confirm-runtime-password").value) { message.textContent = "Passwords do not match."; return; }
  if (value.length < 8 || value.length > 128 || !/^[\x20-\x7e]+$/.test(value)) {
    message.textContent = "Use 8–128 standard printable characters."; return;
  }
  if (!window.chrome?.webview) { message.textContent = "Open WSM Manager to change the password."; return; }
  $("save-runtime-password").disabled = true; message.textContent = "Changing password…";
  window.chrome.webview.postMessage("runtime-password:set:" + value);
};
$("add-app").onclick = addApp;
$("empty-add").onclick = addApp;

// ---------- toast ----------
let toastTimer;
function toast(msg, tone = "") {
  const t = $("toast");
  t.hidden = true; void t.offsetWidth;          // restart the entrance animation
  t.textContent = msg; t.dataset.tone = tone; t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (t.hidden = true), tone === "bad" ? 7000 : 4200);
}

// ---------- polling ----------
async function refreshApps() {
  try { state.apps = await api("/api/apps"); if (!Array.isArray(state.apps)) state.apps = []; } catch { state.apps = []; }
  renderApps();
}
async function refreshRuntime() {
  try {
    const [vm, setup, wins] = await Promise.all([api("/api/vm/status"), api("/api/provision/status"), api("/api/windows")]);
    state.runtime = setup && setup.vm_exists === false ? "not_installed" : vm.state;
    state.setup = setup;
    state.running = new Set(Array.isArray(wins) ? wins.map((w) => w.title) : []);
    if (vm.ram_mb) {
      const used = vm.working_set_mb || 0;
      $("rt-mem").textContent = used
        ? `${(used / 1024).toFixed(1)} GB in use of ${(vm.ram_mb / 1024).toFixed(0)} GB`
        : `Up to ${(vm.ram_mb / 1024).toFixed(0)} GB while Mac apps are open`;
      $("rt-meter").style.width = `${Math.min(100, (used / vm.ram_mb) * 100).toFixed(0)}%`;
    }
  } catch { state.runtime = "unknown"; }
  renderStatus();
  renderApps();
}

// The runtime's disk speed matters more than anything else. Say so once if it's a hard disk.
async function checkStorage() {
  let s; try { s = await api("/api/system/storage"); } catch { return; }
  if (!s || !s.drive) return;
  $("storage-row").hidden = false;
  $("storage-note").textContent = s.slow
    ? `The runtime is on a hard disk (${s.drive}). Mac apps start much faster from an SSD.`
    : `The runtime is on ${s.drive}${s.bus === "nvme" ? " (NVMe SSD)" : s.bus === "usb" ? " (USB drive)" : ""}.`;
  let seen = false; try { seen = sessionStorage.getItem("wsm-slow-disk") === "1"; } catch {}
  if (s.slow && !seen) {
    toast(`Mac apps are on a hard disk (${s.drive}), so they'll start slowly. An SSD makes them start in seconds.`);
    try { sessionStorage.setItem("wsm-slow-disk", "1"); } catch {}
  }
}

$("free-space").onclick = async () => {
  const r = await api("/api/vm/compact", { method: "POST" }).catch(() => null);
  toast(r && r.ok ? "WSM will free up space the next time no Mac app is open for a few minutes." : "Couldn't schedule that. Try again.", r && r.ok ? "ok" : "bad");
};

// macOS 27 is built from the macOS 26 it was installed over, which stays on the disk. Once 27
// runs, Settings offers to delete 26 for its space. WSM asks macOS once (a dry run) and keeps
// the answer; nothing is deleted without the confirmation below.
let macos27Asked = false;
async function checkMacos27() {
  let s; try { s = await api("/api/macos27/status"); } catch { return; }
  if (!s) return;
  const row = $("macos26-row"), note = $("macos26-note"), btn = $("remove-macos26");
  const last = s.last;
  if (last && last.version) {
    // "macOS Tahoe 26.7"; macOS 27 has no name in its own files yet, so its number alone.
    const name = /^26\./.test(last.version) ? "macOS Tahoe" : "macOS";
    $("rt-version").textContent = `${name} ${last.version}`;
  }
  if (s.busy) {
    row.hidden = !(last && last.macos27);
    if (s.phase === "removing") { row.hidden = false; note.textContent = "Removing macOS 26… This takes a few minutes."; btn.disabled = true; }
    setTimeout(checkMacos27, 5000);
    return;
  }
  if (!last && !macos27Asked && state.runtime === "ready") {
    macos27Asked = true;
    await api("/api/macos27/check", { method: "POST" }).catch(() => null);
    setTimeout(checkMacos27, 5000);
    return;
  }
  if (!last || !last.macos27) { row.hidden = true; return; }
  btn.disabled = false;
  if (last.removed) {
    row.hidden = false; btn.hidden = true;
    note.textContent = `Removed. WSM gives the ${(last.frees_mb / 1024).toFixed(0)} GB back to Windows the next time no Mac app is open.`;
  } else if (last.has26) {
    row.hidden = false; btn.hidden = false;
    note.textContent = `macOS 27 was built from macOS 26, which still takes ${(last.frees_mb / 1024).toFixed(0)} GB.` +
      (last.recovery_file ? "" : " It stays: this runtime can't start Recovery without it.");
    btn.disabled = !last.recovery_file;
  } else {
    row.hidden = true;
  }
  if (last.error) note.textContent += ` (${last.error})`;
}
$("remove-macos26").onclick = async () => {
  if (!confirm("Remove macOS 26?\n\nFiles you kept in macOS 26 are deleted, and you can't start macOS 26 again without reinstalling. " +
               "macOS 27, its apps and files stay, and so does Recovery.")) return;
  const r = await api("/api/macos27/remove-26", { method: "POST", body: JSON.stringify({ confirm: true }) }).catch(() => null);
  if (!r || !r.ok) { toast((r && r.error) || "Couldn't start removing macOS 26.", "bad"); return; }
  toast("Removing macOS 26…", "ok");
  setTimeout(checkMacos27, 1000);
};

// Settings > macOS 27 > Build: on a macOS 26 runtime with GPU graphics. WSM downloads Apple's
// macOS 27.2 and Liberator (nullmoth's kit, PolyForm Noncommercial) inside macOS and builds 27
// next to 26; hours, with restarts. The step reached survives a restart of WSM or Windows.
async function checkMacos27Build() {
  const row = $("macos27-build-row"), note = $("macos27-build-note"), btn = $("macos27-build");
  let b, s;
  try { [b, s] = await Promise.all([api("/api/macos27/build"), api("/api/macos27/status")]); } catch { return; }
  if (!b) return;
  const last = s && s.last;
  const on26 = last && !last.macos27 && /^26\./.test(last.version || "");
  if (b.busy || b.state === "running") {
    row.hidden = false; btn.hidden = true;
    note.textContent = `Building macOS 27, step ${b.index + 1} of ${b.count}: ${b.label}…` + (b.detail ? ` (${b.detail})` : "") +
      " You can close this window; WSM carries on.";
    setTimeout(checkMacos27Build, 15000);
    return;
  }
  if (b.state === "done") {
    row.hidden = !(last && last.macos27); btn.hidden = true;
    note.textContent = "macOS 27 is built and starts by itself.";
    return;
  }
  if (b.state === "failed") {
    row.hidden = false; btn.hidden = false; btn.textContent = "Try again";
    note.textContent = `The build stopped at "${b.label}": ${b.error} macOS 26 keeps working. Try again carries on from this step.`;
    return;
  }
  row.hidden = !on26 || state.runtime !== "ready";
  btn.hidden = false; btn.textContent = "Build macOS 27";
  note.textContent = "Experimental. Builds macOS 27 next to this macOS 26: about 30 GB download, 100 GB free space, a few hours. " +
    "macOS 26 stays until you remove it.";
}
$("macos27-license-link").onclick = (e) => { e.preventDefault(); api("/api/macos27/license", { method: "POST" }).catch(() => null); };
$("macos27-build").onclick = async () => {
  if (!confirm("Build macOS 27?\n\nWSM downloads Apple's macOS 27.2 (27 GB) and Liberator inside macOS 26 and builds macOS 27 next to it. " +
               "It takes a few hours; macOS restarts a few times and Mac apps are slow meanwhile. macOS 27 needs GPU acceleration.\n\n" +
               "macOS 26 and its files stay. If the build stops, macOS 26 keeps working.")) return;
  if (!confirm("Liberator is made by nullmoth and is free for noncommercial use only (PolyForm Noncommercial License 1.0.0). " +
               "WSM downloads it from its official release and checks it.\n\nDo you accept Liberator's license?")) return;
  const r = await api("/api/macos27/build", { method: "POST", body: JSON.stringify({ confirm: true, license: true }) }).catch(() => null);
  if (!r || !r.ok) { toast((r && r.error) || "Couldn't start building macOS 27.", "bad"); return; }
  toast("Building macOS 27…", "ok");
  setTimeout(checkMacos27Build, 1000);
};

refreshApps();
refreshRuntime();
pollInstall();
setTimeout(checkMacos27Build, 4000);
setInterval(checkMacos27Build, 60000);
checkStorage();
setTimeout(checkMacos27, 3000);
setInterval(() => { if (!$("macos26-row").hidden || !macos27Asked) checkMacos27(); }, 60000);
setInterval(refreshRuntime, 2500);
// Pick up App Store registrations even if an automatic job starts and finishes between polls.
setInterval(refreshApps, 10000);

// Deep link: WsmManager.exe --settings opens straight to Settings.
if (location.hash === "#settings") setSettings(true);

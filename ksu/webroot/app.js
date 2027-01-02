/* SPDX-License-Identifier: GPL-3.0-only
 *
 * KernelSU module WebUI for droid-lkm-suite.
 *
 * The bridge contract is the one KernelSU documents for `kernelsu.exec`:
 * ksu.exec(command, jsonOptions, callbackName) and the manager calls
 * window[callbackName](errno, stdout, stderr).  It is NOT a Promise API.
 * Nothing here fabricates a result: without the bridge every action is
 * disabled, and output always shows the real errno/stdout/stderr.
 */
(function () {
	"use strict";

	var MODDIR = "/data/adb/modules/droid_lkm_suite";
	var TOOL = MODDIR + "/bin/dnskctl";
	var LANG_KEY = "dnsk.webui.lang";
	var POLL_MS = 4000;
	var MODULES = ["core", "ns", "devtmpfs", "netfilter", "ipset", "cgpids", "tmpfsx"];
	var DEPS = {
		core: [],
		ns: ["core"],
		devtmpfs: ["core"],
		netfilter: ["core"],
		ipset: ["core", "ns"],
		cgpids: ["core"],
		tmpfsx: ["core"]
	};

	var I18N = {
		zh: {
			title: "Droid LKM Suite",
			kmiPending: "读取内核信息…",
			bridgeChecking: "正在检测 KSU WebUI 桥…",
			bridgeOk: "KSU WebUI 桥可用，命令通过 dnskctl 以 root 执行",
			bridgeMissing: "KSU WebUI 桥不可用（缺少 window.ksu.exec）。所有操作已禁用，本页不会显示任何虚构结果。",
			overviewTitle: "运行概览",
			kernelLabel: "内核",
			loadedLabel: "已加载服务",
			healthyLabel: "健康服务",
			coreStatusTitle: "core 状态明细",
			servicesTitle: "服务",
			diagTitle: "诊断与日志",
			diagHint: "每个服务卡片上的“日志”按钮只显示该服务的事件。",
			navHome: "概览",
			navServices: "服务",
			navDiag: "诊断",
			refresh: "刷新",
			emptyModules: "还没有读取到服务状态。",
			outputTitle: "结果",
			close: "关闭",
			btnCap: "能力",
			btnProbe: "探测",
			btnDoctor: "崩溃诊断",
			btnLogs: "全部日志",
			absent: "未加载",
			loaded: "已加载",
			ready: "健康",
			referenced: "有引用",
			stopped: "已停止",
			start: "启动",
			stop: "停止",
			restart: "重启",
			reload: "重载",
			logs: "日志",
			refcnt: "引用",
			holders: "被引用",
			deps: "依赖",
			dependants: "被依赖",
			healthy: "健康",
			running: "执行中…",
			done: "退出码",
			monitorFailed: "状态读取失败",
			busy: "上一个命令尚未结束。",
			stopConfirm: "停止该服务会先还原内核 hook，再移除模块。继续？",
			restartConfirm: "重启会先停止再重新加载该服务。继续？",
			noBridge: "命令未执行：KSU WebUI 桥不可用。",
			cancel: "取消",
			confirmAction: "继续",
			exitUnknown: "未知"
		},
		en: {
			title: "Droid LKM Suite",
			kmiPending: "Reading kernel info…",
			bridgeChecking: "Checking the KSU WebUI bridge…",
			bridgeOk: "KSU WebUI bridge available; commands run through dnskctl as root",
			bridgeMissing: "KSU WebUI bridge unavailable (window.ksu.exec is missing). Every action is disabled and this page shows no fabricated result.",
			overviewTitle: "Overview",
			kernelLabel: "Kernel",
			loadedLabel: "Loaded services",
			healthyLabel: "Healthy services",
			coreStatusTitle: "Core status details",
			servicesTitle: "Services",
			diagTitle: "Diagnostics and logs",
			diagHint: "The Logs action on each service card shows only that service's events.",
			navHome: "Overview",
			navServices: "Services",
			navDiag: "Diagnostics",
			refresh: "Refresh",
			emptyModules: "No service state has been read yet.",
			outputTitle: "Result",
			close: "Close",
			btnCap: "Capabilities",
			btnProbe: "Probe",
			btnDoctor: "Crash doctor",
			btnLogs: "All logs",
			absent: "Not loaded",
			loaded: "Loaded",
			ready: "Healthy",
			referenced: "Referenced",
			stopped: "Stopped",
			start: "Start",
			stop: "Stop",
			restart: "Restart",
			reload: "Reload",
			logs: "Logs",
			refcnt: "refs",
			holders: "held by",
			deps: "depends on",
			dependants: "required by",
			healthy: "Healthy",
			running: "running…",
			done: "exit",
			monitorFailed: "Could not read state",
			busy: "The previous command is still running.",
			stopConfirm: "Stopping restores kernel hooks first, then removes the module. Continue?",
			restartConfirm: "Restart stops the service and loads it again. Continue?",
			noBridge: "Command not executed: the KSU WebUI bridge is unavailable.",
			cancel: "Cancel",
			confirmAction: "Continue",
			exitUnknown: "unknown"
		}
	};

	var lang = "en";
	var busy = false;
	var runStarted = false;
	var pollTimer = null;
	var lastState = null;
	var expanded = {};

	function byId(id) {
		return document.getElementById(id);
	}

	var el = {
		out: byId("out"),
		outMeta: byId("out-meta"),
		bridge: byId("bridge"),
		list: byId("module-list"),
		empty: byId("module-empty"),
		kmi: byId("kmi-line"),
		homeKernel: byId("home-kernel"),
		kpiLoaded: byId("kpi-loaded"),
		kpiHealthy: byId("kpi-healthy"),
		coreStatus: byId("home-core-status"),
		loaderLine: byId("loader-line"),
		sheet: byId("sheet"),
		backdrop: byId("sheet-backdrop"),
		close: byId("sheet-close"),
		refresh: byId("refresh"),
		confirm: byId("confirm"),
		confirmBackdrop: byId("confirm-backdrop"),
		confirmText: byId("confirm-text"),
		confirmOk: byId("confirm-ok"),
		confirmCancel: byId("confirm-cancel")
	};

	function t(key) {
		var table = I18N[lang] || I18N.en;
		return Object.prototype.hasOwnProperty.call(table, key) ? table[key] : key;
	}

	/* ---------------- KSU bridge ---------------- */

	function bridge() {
		if (typeof window.ksu === "undefined" || window.ksu === null) {
			return null;
		}
		if (typeof window.ksu.exec !== "function") {
			return null;
		}
		return window.ksu;
	}

	var callbackSeq = 0;

	function exec(command, options) {
		return new Promise(function (resolve, reject) {
			var api = bridge();
			if (!api) {
				reject(new Error(t("noBridge")));
				return;
			}
			callbackSeq += 1;
			var name = "__dnsk_exec_" + Date.now() + "_" + callbackSeq;
			var settled = false;

			function cleanup() {
				try {
					delete window[name];
				} catch (err) {
					window[name] = undefined;
				}
			}

			window[name] = function (errno, stdout, stderr) {
				if (settled) {
					return;
				}
				settled = true;
				cleanup();
				resolve({
					errno: typeof errno === "number" ? errno : Number(errno),
					stdout: typeof stdout === "string" ? stdout : (stdout == null ? "" : String(stdout)),
					stderr: typeof stderr === "string" ? stderr : (stderr == null ? "" : String(stderr))
				});
			};

			try {
				api.exec(command, JSON.stringify(options || {}), name);
			} catch (err) {
				settled = true;
				cleanup();
				reject(err);
				return;
			}

			setTimeout(function () {
				if (settled) {
					return;
				}
				settled = true;
				cleanup();
				reject(new Error(t("monitorFailed") + " (bridge timeout)"));
			}, 60000);
		});
	}

	function hasBridge() {
		return bridge() !== null;
	}

	function setBridgeState(available) {
		if (available) {
			el.bridge.className = "banner banner-ok";
			el.bridge.textContent = t("bridgeOk");
		} else {
			el.bridge.className = "banner banner-warn";
			el.bridge.textContent = t("bridgeMissing");
		}
		syncControls();
	}

	function syncControls() {
		var ok = hasBridge() && !busy;
		if (el.refresh) {
			el.refresh.disabled = !ok;
		}
		Array.prototype.forEach.call(
			document.querySelectorAll("[data-cmd]"),
			function (node) {
				node.disabled = !ok;
			}
		);
		renderList(lastState);
	}

	/* ---------------- in-page confirm ---------------- */

	var confirmState = null;

	function askConfirm(message) {
		return new Promise(function (resolve) {
			confirmState = resolve;
			el.confirmText.textContent = message;
			el.confirm.hidden = false;
			el.confirmBackdrop.hidden = false;
			el.confirmOk.focus();
		});
	}

	function settleConfirm(value) {
		if (!confirmState) {
			return;
		}
		var resolve = confirmState;
		confirmState = null;
		el.confirm.hidden = true;
		el.confirmBackdrop.hidden = true;
		resolve(value);
	}

	function openSheet() {
		el.sheet.hidden = false;
		el.backdrop.hidden = false;
		document.body.classList.add("sheet-open");
	}

	function closeSheet() {
		el.sheet.hidden = true;
		el.backdrop.hidden = true;
		document.body.classList.remove("sheet-open");
	}

	function writeOutput(header, text) {
		el.outMeta.textContent = header;
		el.out.textContent = text;
		el.out.scrollTop = 0;
	}

	function showCommandResult(command, res) {
		var code = res && typeof res.errno === "number" && isFinite(res.errno) ?
			String(res.errno) : t("exitUnknown");
		var parts = [];
		if (res && res.stdout) {
			parts.push(res.stdout.replace(/\s+$/, ""));
		}
		if (res && res.stderr) {
			parts.push("[stderr]\n" + res.stderr.replace(/\s+$/, ""));
		}
		writeOutput("$ " + command + "\n" + t("done") + ": " + code,
			parts.length ? parts.join("\n") : "—");
		openSheet();
	}

	function run(command, options) {
		if (busy) {
			writeOutput("$ " + command, t("busy"));
			openSheet();
			return Promise.resolve(null);
		}
		if (!hasBridge()) {
			writeOutput("$ " + command, t("noBridge"));
			openSheet();
			setBridgeState(false);
			return Promise.resolve(null);
		}
		busy = true;
		runStarted = true;
		writeOutput("$ " + command, t("running"));
		openSheet();
		syncControls();

		return exec(command, options).then(function (res) {
			showCommandResult(command, res);
			return res;
		}, function (err) {
			var message = err && err.message ? err.message : String(err);
			writeOutput("$ " + command, message);
			openSheet();
			return null;
		}).then(function (res) {
			busy = false;
			syncControls();
			return res;
		});
	}

	/* ---------------- state polling ---------------- */

	function parseMonitor(res) {
		if (!res || typeof res.stdout !== "string" || res.stdout === "") {
			return null;
		}
		var line = res.stdout.trim().split("\n").pop();
		try {
			return JSON.parse(line);
		} catch (err) {
			return null;
		}
	}

	function serviceState(state, name) {
		if (!state) {
			return null;
		}
		if (state.services && state.services[name]) {
			return state.services[name];
		}
		if (state.modules && state.modules[name]) {
			var raw = state.modules[name];
			var loaded = raw.state === "loaded";
			var healthy = loaded && String(raw.refcnt) === "0" && !raw.holders;
			return {
				state: raw.state,
				health: loaded ? (healthy ? "ready" : "referenced") : "stopped",
				refcnt: raw.refcnt,
				holders: raw.holders,
				deps: DEPS[name] || [],
				dependants: []
			};
		}
		return null;
	}

	function renderList(state) {
		if (!el.list) {
			return;
		}
		while (el.list.firstChild) {
			el.list.removeChild(el.list.firstChild);
		}
		var any = false;
		MODULES.forEach(function (name) {
			var entry = serviceState(state, name);
			if (!entry) {
				return;
			}
			any = true;
			el.list.appendChild(buildRow(name, entry));
		});
		if (el.empty) {
			el.empty.hidden = any;
		}
	}

	function makeButton(label, className, disabled, handler) {
		var button = document.createElement("button");
		button.type = "button";
		button.className = className;
		button.textContent = label;
		button.disabled = disabled;
		button.addEventListener("click", handler);
		return button;
	}

	function buildRow(name, entry) {
		var li = document.createElement("li");
		li.className = "module-item";

		var main = document.createElement("div");
		main.className = "module-main";
		var title = document.createElement("div");
		title.className = "module-name";
		var code = document.createElement("code");
		code.textContent = name;
		title.appendChild(code);
		title.appendChild(badgeFor(entry));
		main.appendChild(title);

		var meta = document.createElement("p");
		meta.className = "module-meta";
		meta.textContent = metaText(entry);
		main.appendChild(meta);

		var expandBtn = makeButton(
			expanded[name] ? "−" : "+", "icon-btn", false,
			function () {
				expanded[name] = !expanded[name];
				renderList(lastState);
			}
		);
		expandBtn.setAttribute("aria-label",
			(expanded[name] ? "collapse " : "expand ") + name);
		title.appendChild(expandBtn);
		li.appendChild(main);

		if (expanded[name]) {
			var details = document.createElement("pre");
			details.className = "service-details";
			details.textContent =
				t("health") + ": " + (entry.health || "?") + "\n" +
				t("refcnt") + ": " + (entry.refcnt == null ? "-" : entry.refcnt) + "\n" +
				t("holders") + ": " + ((entry.holders || "").replace(/\s+$/, "") || "-") + "\n" +
				t("deps") + ": " + ((entry.deps || []).join(", ") || "-") + "\n" +
				t("dependants") + ": " + ((entry.dependants || []).join(", ") || "-");
			li.appendChild(details);
		}

		var actions = document.createElement("div");
		actions.className = "module-actions";
		var disabled = busy || !hasBridge();
		var loaded = entry.state === "loaded";
		if (!loaded) {
			actions.appendChild(makeButton(t("start"), "module-action", disabled, function () {
				run(TOOL + " start " + name, { cwd: MODDIR }).then(refreshState);
			}));
		} else {
			actions.appendChild(makeButton(t("stop"), "module-action", disabled, function () {
				askConfirm(t("stopConfirm")).then(function (ok) {
					if (ok) {
						run(TOOL + " stop " + name, { cwd: MODDIR }).then(refreshState);
					}
				});
			}));
			actions.appendChild(makeButton(t("restart"), "module-action", disabled, function () {
				askConfirm(t("restartConfirm")).then(function (ok) {
					if (ok) {
						run(TOOL + " restart " + name, { cwd: MODDIR }).then(refreshState);
					}
				});
			}));
			actions.appendChild(makeButton(t("reload"), "module-action", disabled, function () {
				run(TOOL + " reload " + name, { cwd: MODDIR }).then(refreshState);
			}));
		}
		actions.appendChild(makeButton(t("logs"), "module-action", disabled, function () {
			run(TOOL + " logs " + name + " 100", { cwd: MODDIR });
		}));
		li.appendChild(actions);
		return li;
	}

	function badgeFor(entry) {
		var span = document.createElement("span");
		if (entry.state !== "loaded") {
			span.className = "badge badge-idle";
			span.textContent = t("absent");
			return span;
		}
		span.className = entry.health === "ready" ? "badge badge-ok" : "badge badge-lock";
		span.textContent = entry.health === "ready" ? t("ready") : t("referenced");
		return span;
	}

	function metaText(entry) {
		var bits = [];
		if (entry.refcnt !== undefined && entry.refcnt !== null) {
			bits.push(t("refcnt") + " " + entry.refcnt);
		}
		if (entry.holders) {
			bits.push(t("holders") + " " + entry.holders.replace(/\s+$/, ""));
		}
		if (entry.deps && entry.deps.length) {
			bits.push(t("deps") + " " + entry.deps.join(","));
		}
		return bits.join(" · ");
	}

	function refreshState() {
		if (!hasBridge()) {
			return Promise.resolve(null);
		}
		return exec(TOOL + " monitor --json", { cwd: MODDIR }).then(function (res) {
			var state = parseMonitor(res);
			if (!state) {
				return null;
			}
			lastState = state;
			applyState(state);
			return state;
		}, function () {
			return null;
		});
	}

	function applyState(state) {
		var total = 0;
		var loaded = 0;
		var healthy = 0;
		MODULES.forEach(function (name) {
			var entry = serviceState(state, name);
			if (!entry) {
				return;
			}
			total += 1;
			if (entry.state === "loaded") {
				loaded += 1;
				if (entry.health === "ready") {
					healthy += 1;
				}
			}
		});
		el.kpiLoaded.textContent = loaded + "/" + total;
		el.kpiHealthy.textContent = String(healthy);
		var release = state.release || "";
		var kmi = state.kmi || "—";
		if (el.homeKernel) {
			el.homeKernel.textContent = release ? (kmi + " · " + release) : kmi;
		}
		el.kmi.textContent = kmi + (state.core_loaded ? " · core" : "");
		if (el.coreStatus) {
			el.coreStatus.textContent = state.core_status || "—";
		}
		if (el.loaderLine && state.loader) {
			el.loaderLine.textContent = "loader: " + (state.loader.name || "?") +
				" (" + (state.loader.source || "?") + ")";
		}
		renderList(state);
	}

	function schedulePoll() {
		if (pollTimer) {
			window.clearTimeout(pollTimer);
		}
		pollTimer = window.setTimeout(function () {
			refreshState().then(schedulePoll, schedulePoll);
		}, POLL_MS);
	}

	/* ---------------- navigation ---------------- */

	function showPage(page) {
		["home", "services", "diag"].forEach(function (name) {
			var section = byId("page-" + name);
			if (section) {
				section.hidden = name !== page;
			}
			var nav = byId("nav-" + name);
			if (nav) {
				nav.setAttribute("aria-selected", name === page ? "true" : "false");
			}
		});
	}

	/* ---------------- language ---------------- */

	function applyLang(next) {
		lang = next === "zh" ? "zh" : "en";
		document.documentElement.lang = lang === "zh" ? "zh-CN" : "en";
		Array.prototype.forEach.call(
			document.querySelectorAll("[data-i18n]"),
			function (node) {
				var key = node.getAttribute("data-i18n");
				if (key) {
					node.textContent = t(key);
				}
			}
		);
		Array.prototype.forEach.call(
			document.querySelectorAll("[data-i18n-label]"),
			function (node) {
				var key = node.getAttribute("data-i18n-label");
				if (key) {
					node.setAttribute("aria-label", t(key));
				}
			}
		);
		Array.prototype.forEach.call(
			document.querySelectorAll("[data-lang]"),
			function (btn) {
				btn.setAttribute("aria-pressed",
					btn.getAttribute("data-lang") === lang ? "true" : "false");
			}
		);
		setBridgeState(hasBridge());
		if (lastState) {
			applyState(lastState);
		}
		if (!runStarted) {
			writeOutput(t("outputTitle"), "—");
		}
		try {
			window.localStorage.setItem(LANG_KEY, lang);
		} catch (err) {
			/* storage may be unavailable inside the WebView sandbox */
		}
	}

	/* ---------------- wiring ---------------- */

	Array.prototype.forEach.call(
		document.querySelectorAll("[data-lang]"),
		function (btn) {
			btn.addEventListener("click", function () {
				applyLang(btn.getAttribute("data-lang"));
			});
		}
	);

	Array.prototype.forEach.call(
		document.querySelectorAll("[data-page]"),
		function (btn) {
			btn.addEventListener("click", function () {
				showPage(btn.getAttribute("data-page"));
			});
		}
	);

	Array.prototype.forEach.call(
		document.querySelectorAll("[data-cmd]"),
		function (btn) {
			btn.addEventListener("click", function () {
				run(TOOL + " " + btn.getAttribute("data-cmd"), { cwd: MODDIR });
			});
		}
	);

	if (el.refresh) {
		el.refresh.addEventListener("click", function () {
			refreshState();
		});
	}

	if (el.close) {
		el.close.addEventListener("click", closeSheet);
	}
	if (el.backdrop) {
		el.backdrop.addEventListener("click", closeSheet);
	}
	if (el.confirmOk) {
		el.confirmOk.addEventListener("click", function () {
			settleConfirm(true);
		});
	}
	if (el.confirmCancel) {
		el.confirmCancel.addEventListener("click", function () {
			settleConfirm(false);
		});
	}
	if (el.confirmBackdrop) {
		el.confirmBackdrop.addEventListener("click", function () {
			settleConfirm(false);
		});
	}

	document.addEventListener("visibilitychange", function () {
		if (document.hidden) {
			if (pollTimer) {
				window.clearTimeout(pollTimer);
				pollTimer = null;
			}
			return;
		}
		refreshState().then(schedulePoll, schedulePoll);
	});

	var saved = null;
	try {
		saved = window.localStorage.getItem(LANG_KEY);
	} catch (err) {
		saved = null;
	}
	if (saved === "zh" || saved === "en") {
		lang = saved;
	} else {
		lang = (navigator.language || "").toLowerCase().indexOf("zh") === 0 ?
			"zh" : "en";
	}
	applyLang(lang);
	showPage("home");
	closeSheet();
	refreshState().then(schedulePoll, schedulePoll);
})();

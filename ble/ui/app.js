(function () {
  "use strict";

  var POLL_MS = 500;
  var MIN_STALE_S = 8;        // a device is lost after max(8 s, 3 x its packet interval)
  var WEAK_DBM = -85;
  var SVG_NS = "http://www.w3.org/2000/svg";

  var $ = function (id) { return document.getElementById(id); };
  var els = {
    rows: $("rows"), table: $("devices"), empty: $("empty"), status: $("scan-status"),
    demo: $("demo-badge"), alert: $("alert"), others: $("show-others"), search: $("name-search"),
    pause: $("btn-pause"), clear: $("btn-clear"), detail: $("detail"),
    name: $("d-name"), mac: $("d-mac"), time: $("d-time"), date: $("d-date"), heroAge: $("d-hero-age"),
    dump: $("d-dump"), dumpNote: $("d-dump-note"), statsH: $("stats-h"), stats: $("d-stats"),
    wave: $("wave"), waveRead: $("wave-read"), waveWin: $("wave-win"), waveMetric: $("wave-metric"),
    log: $("d-log")
  };

  var rowOf = new Map();      // address -> { tr, cells, ... }
  var colorOf = new Map();    // address -> 0..2
  var selected = null;
  var lastState = null;
  var lastShown = [];
  var lastNow = 0;
  var paused = false;
  var sort = { key: "rssi", dir: "desc" };
  var waveWindow = 60;
  var metric = "temp";
  var hoverX = null;
  var query = "";             // text in the name search box, lower case and trimmed
  var emptyTitle = null;      // original "no board yet" heading, restored when the search is cleared

  try { els.others.checked = localStorage.getItem("showOthers") === "1"; } catch (e) { /* storage blocked */ }
  try { els.search.value = localStorage.getItem("nameSearch") || ""; } catch (e) { /* storage blocked */ }
  query = els.search.value.trim().toLowerCase();

  // A device matches when its name (or MAC address) contains the typed text, ignoring case.
  function matches(d) {
    return (d.name || "").toLowerCase().indexOf(query) >= 0 || d.address.toLowerCase().indexOf(query) >= 0;
  }

  function pad(n) { return (n < 10 ? "0" : "") + n; }
  function clock(ts) { var d = new Date(ts * 1000); return pad(d.getHours()) + ":" + pad(d.getMinutes()) + ":" + pad(d.getSeconds()); }
  function hex2(n) { return (n < 16 ? "0" : "") + n.toString(16).toUpperCase(); }
  function hex4(n) { var s = n.toString(16).toUpperCase(); while (s.length < 4) s = "0" + s; return s; }
  function minus(v) { return String(v).replace("-", "−"); }
  function signed(v, digits) { return (v > 0 ? "+" : "") + minus(v.toFixed(digits)); }
  function el(tag, cls, text) {
    var node = document.createElement(tag);
    if (cls) node.className = cls;
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function svg(tag, attrs) {
    var node = document.createElementNS(SVG_NS, tag);
    for (var k in attrs) node.setAttribute(k, attrs[k]);
    return node;
  }

  /* ---- decoded values -------------------------------------------------- */

  function timeText(f) { return f && f.hour !== null ? pad(f.hour) + ":" + pad(f.minute) + ":" + pad(f.second) : null; }
  function dateText(f) { return f && f.day !== null ? pad(f.day) + "/" + pad(f.month) + "/20" + pad(f.year) : null; }
  function tempText(f) { return f && f.temp !== null ? f.temp.toFixed(1) : null; }
  function humText(f) { return f && f.hum !== null ? f.hum.toFixed(1) : null; }
  function shortName(d) {
    if (!d.is_attcard) return d.name || "(không tên)";
    return (d.name || "ATT") + " " + d.address.slice(-2);
  }
  function staleAfter(d) { return Math.max(MIN_STALE_S, d.interval ? d.interval * 3 : 0); }
  function ageOf(d, now) { return Math.max(0, now - d.last_seen); }
  function ageText(age) { return age < 10 ? age.toFixed(1) + " s" : Math.round(age) + " s"; }
  function devClass(d) { return d.is_attcard && colorOf.has(d.address) ? "dev-" + colorOf.get(d.address) : ""; }

  /* ---- table ----------------------------------------------------------- */

  function createRow(d) {
    var tr = el("tr");
    tr.tabIndex = -1;
    tr.setAttribute("data-address", d.address);
    var c = {
      name: el("td", "name"), mac: el("td", "mono"), rssi: el("td", "num rssi"),
      temp: el("td", "num"), hum: el("td", "num"), packets: el("td", "num"), time: el("td", "num"), age: el("td", "num age")
    };
    var dot = el("span", "dot"), label = el("span");
    c.name.appendChild(dot); c.name.appendChild(label);
    var val = el("span"), flag = el("span", "flag");
    c.rssi.appendChild(val); c.rssi.appendChild(flag);
    ["name", "mac", "rssi", "temp", "hum", "packets", "time", "age"].forEach(function (k) { tr.appendChild(c[k]); });
    tr.addEventListener("click", function () { select(d.address); });
    return { tr: tr, c: c, dot: dot, label: label, val: val, flag: flag };
  }

  function updateRow(row, d, now) {
    var age = ageOf(d, now);
    var lost = age > staleAfter(d);
    var weak = d.rssi < WEAK_DBM;
    row.tr.classList.toggle("is-other", !d.is_attcard);
    row.tr.classList.toggle("lost", lost);
    row.tr.classList.toggle("weak", weak && !lost);
    row.tr.className = row.tr.className.replace(/\bdev-\d\b/g, "").trim();
    if (devClass(d)) row.tr.classList.add(devClass(d));
    row.dot.className = "dot " + devClass(d);
    row.tr.setAttribute("aria-selected", String(d.address === selected));
    row.tr.tabIndex = d.address === selected ? 0 : -1;
    row.label.textContent = shortName(d);
    row.c.mac.textContent = d.address;
    row.val.textContent = minus(d.rssi);
    row.flag.textContent = weak && !lost ? "yếu" : "";
    row.c.temp.textContent = tempText(d.fields) || "—";
    row.c.hum.textContent = humText(d.fields) || "—";
    row.c.packets.textContent = String(d.packets);
    row.c.time.textContent = timeText(d.fields) || "—";
    row.c.age.textContent = lost ? "mất tín hiệu " + ageText(age) : ageText(age);
  }

  function sortValue(d, key, now) {
    if (key === "rssi") return d.rssi;
    if (key === "packets") return d.packets;
    if (key === "age") return ageOf(d, now);
    if (key === "name") return shortName(d).toLowerCase();
    return d.address;
  }

  function setSortHeaders() {
    Array.prototype.forEach.call(document.querySelectorAll("thead th"), function (th) {
      var b = th.querySelector("button");
      if (!b) return;
      if (b.getAttribute("data-sort") === sort.key) th.setAttribute("aria-sort", sort.dir === "asc" ? "ascending" : "descending");
      else th.removeAttribute("aria-sort");
    });
  }

  Array.prototype.forEach.call(document.querySelectorAll("thead th button"), function (b) {
    b.addEventListener("click", function () {
      var key = b.getAttribute("data-sort");
      if (sort.key === key) sort.dir = sort.dir === "asc" ? "desc" : "asc";
      else { sort.key = key; sort.dir = (key === "rssi" || key === "packets") ? "desc" : "asc"; }
      if (lastState) render(lastState);
    });
  });

  function select(address) {
    if (selected === address) return;
    selected = address;
    if (lastState) render(lastState);
  }

  /* ---- hex dump -------------------------------------------------------- */

    function renderDump(d) {
    var root = els.dump;
    root.textContent = "";
    els.dumpNote.textContent = "";
    if (!d || !d.raw || !d.fields) {
      els.dumpNote.textContent = d ? "Thiết bị này không gửi manufacturer data của board cảm biến." : "";
      return;
    }
    // company ID (low byte first), then the 12 data bytes as received (BCD):
    // temp x10 (2), humidity x10 (2), hour, minute, second, day, month, year, status, seq
    var cid = lastState && lastState.company_id !== undefined ? lastState.company_id : 0;
    var bytes = [cid & 0xFF, (cid >> 8) & 0xFF].concat(d.raw);
    var names = [
      { at: 0, span: 2, text: "ID hãng" }, { at: 2, span: 2, text: "Nhiệt độ" }, { at: 4, span: 2, text: "Độ ẩm" },
      { at: 6, span: 3, text: "Giờ RTC" }, { at: 9, span: 3, text: "Ngày RTC" },
      { at: 12, span: 1, text: "Cờ" }, { at: 13, span: 1, text: "Seq" }
    ];

    root.style.gridTemplateColumns = "repeat(" + bytes.length + ", 1.65rem)";
    function cell(cls, text, col, span) {
      var c = el("div", cls, text);
      c.style.gridColumn = (col + 1) + " / span " + (span || 1);
      return c;
    }
    function decimal(i, v) {
      if (i < 2) return "";
      if (i >= 2 && i <= 11) return v === 0xFF ? "—" : hex2(v).replace(/^0/, "");   // BCD digits read as decimal
      return String(v);
    }

    bytes.forEach(function (v, i) { root.appendChild(cell("hex", hex2(v), i)); });
    bytes.forEach(function (v, i) { root.appendChild(cell("dec", decimal(i, v), i)); });
    names.forEach(function (n) { root.appendChild(cell("fname", n.text, n.at, n.span)); });
  }

  /* ---- analysis -------------------------------------------------------- */

  function renderStats(d) {
    var box = els.stats;
    box.textContent = "";
    if (!d) return;
    var span = waveWindow === 300 ? "5 phút" : waveWindow + " s";
    var rs = d.history.filter(function (p) { return p[0] >= -waveWindow; }).map(function (p) { return p[1]; });
    var os = d.offset_history.filter(function (p) { return p[0] >= -waveWindow; }).map(function (p) { return p[1]; });
    var line1 = "RSSI: --";
    if (rs.length) {
      var sum = rs.reduce(function (a, b) { return a + b; }, 0);
      line1 = "RSSI trung bình " + minus((sum / rs.length).toFixed(1)) + " dBm, dao động " + minus(Math.min.apply(null, rs)) + " đến " + minus(Math.max.apply(null, rs));
    }
    var skew = "cần cả giờ và ngày để tính độ lệch RTC";
    if (os.length) {
      var osum = os.reduce(function (a, b) { return a + b; }, 0);
      skew = "Lệch RTC " + signed(osum / os.length, 1) + " s";
    }
    box.appendChild(el("p", "", line1));
    box.appendChild(el("p", "", skew + ", " + rs.length + " gói trong " + span));
    var f = d.fields;
    if (f) {
      box.appendChild(el("p", "", "Board: DHT11 " + (f.dht_ok ? "OK" : "lỗi") + (f.stale ? " (giá trị cũ)" : "") + ", RTC " + (f.rtc_ok ? "OK" : "lỗi") + ", số thứ tự gói " + f.seq));
    }
  }

  /* ---- waveform -------------------------------------------------------- */

  function niceTicks(min, max) {
    var raw = (max - min) / 6;
    var mag = Math.pow(10, Math.floor(Math.log(raw) / Math.LN10));
    var step = [1, 2, 5, 10].map(function (m) { return m * mag; }).filter(function (s) { return s >= raw; })[0];
    var ticks = [];
    for (var v = Math.ceil(min / step) * step; v <= max + 1e-9; v += step) ticks.push(Math.round(v * 1000) / 1000);
    return { ticks: ticks, step: step };
  }

  function waveSpec(shown) {
    if (metric === "rssi") {
      var t = [];
      for (var v = -40; v >= -90; v -= 10) t.push(v);
      return { min: -95, max: -40, ticks: t, decimals: 0, unit: "dBm", get: function (d) { return d.history; }, weak: true };
    }
    var key = metric === "temp" ? "temp_history" : (metric === "hum" ? "hum_history" : "offset_history");
    var unit = metric === "temp" ? "°C" : (metric === "hum" ? "%" : "s");
    var vals = [];
    shown.forEach(function (d) {
      d[key].forEach(function (p) { if (p[0] >= -waveWindow) vals.push(p[1]); });
    });
    var span0 = metric === "offset" ? 3 : 4;
    var lo = vals.length ? Math.min.apply(null, vals) : (metric === "hum" ? 40 : -2);
    var hi = vals.length ? Math.max.apply(null, vals) : (metric === "hum" ? 70 : 2);
    if (hi - lo < span0) { var mid = (hi + lo) / 2; lo = mid - span0 / 2; hi = mid + span0 / 2; }
    var pad2 = (hi - lo) * 0.1;
    lo -= pad2; hi += pad2;
    var nt = niceTicks(lo, hi);
    return { min: lo, max: hi, ticks: nt.ticks, decimals: nt.step < 1 ? 1 : 0, unit: unit, get: function (d) { return d[key]; }, weak: false };
  }

  function renderWave(shown, now) {
    var root = els.wave;
    var box = root.parentNode;
    var W = Math.max(320, Math.floor(box.clientWidth));
    var H = Math.max(240, Math.floor(box.clientHeight));
    var L = 50, R = 104, T = 26, B = 28;
    var pw = W - L - R, ph = H - T - B;
    root.setAttribute("viewBox", "0 0 " + W + " " + H);
    root.textContent = "";
    var spec = waveSpec(shown);
    function x(sec) { return L + pw * (1 + sec / waveWindow); }
    function y(v) { var c = Math.max(spec.min, Math.min(spec.max, v)); return T + ph * (spec.max - c) / (spec.max - spec.min); }
    function text(cls, tx, ty, anchor, content) {
      var t = svg("text", { class: cls, x: tx, y: ty, "text-anchor": anchor });
      t.textContent = content;
      root.appendChild(t);
    }

    spec.ticks.forEach(function (v, i) {
      root.appendChild(svg("line", { class: v === 0 && metric === "offset" ? "zero" : (i % 2 === 0 ? "gl gl-major" : "gl"), x1: L, x2: W - R, y1: y(v), y2: y(v) }));
      text("al", L - 7, y(v) + 4, "end", minus(v.toFixed(spec.decimals)));
    });
    var nx = pw < 420 ? 3 : 6;   // fewer time ticks on a narrow plot so labels do not collide
    for (var i = 0; i <= nx; i++) {
      var sec = -waveWindow + i * waveWindow / nx;
      root.appendChild(svg("line", { class: i % 2 === 0 ? "gl gl-major" : "gl", x1: x(sec), x2: x(sec), y1: T, y2: T + ph }));
      text("al", x(sec), H - 8, i === 0 ? "start" : (i === nx ? "end" : "middle"), i === nx ? "bây giờ" : String(Math.round(sec)) + " s");
    }
    text("al", L - 7, T - 10, "end", spec.unit);
    if (spec.weak) {
      root.appendChild(svg("line", { class: "weak-line", x1: L, x2: W - R, y1: y(WEAK_DBM), y2: y(WEAK_DBM) }));
      text("weak-label", W - R - 6, y(WEAK_DBM) + 15, "end", "yếu dưới " + minus(WEAK_DBM));
    }
    root.appendChild(svg("rect", { class: "plot-frame", x: L, y: T, width: pw, height: ph }));

    var ordered = shown.filter(function (d) { return d.address !== selected; })
      .concat(shown.filter(function (d) { return d.address === selected; }));
    var labels = [];
    var selHist = null;
    var any = false;
    ordered.forEach(function (d) {
      var h = spec.get(d).filter(function (p) { return p[0] >= -waveWindow; });
      if (h.length < 2) return;
      any = true;
      var isSel = d.address === selected;
      var cls = "wave-line " + devClass(d) + (isSel ? " sel" : "") + (d.is_attcard ? "" : " other");
      var g = svg("g", { class: devClass(d) });
      g.appendChild(svg("polyline", { class: cls, points: h.map(function (p) { return x(p[0]).toFixed(1) + "," + y(p[1]).toFixed(1); }).join(" ") }));
      root.appendChild(g);
      var last = h[h.length - 1];
      labels.push({ y: y(last[1]), x: x(last[0]), text: shortName(d), sel: isSel, cls: devClass(d) });
      if (isSel) selHist = h;
    });
    labels.sort(function (a, b) { return a.y - b.y; });
    for (var k = 1; k < labels.length; k++) if (labels[k].y - labels[k - 1].y < 15) labels[k].y = labels[k - 1].y + 15;
    labels.forEach(function (l) {
      var g = svg("g", { class: l.cls });
      g.appendChild(svg("rect", { class: "wave-end" + (l.sel ? " sel" : ""), x: l.x - 3.5, y: l.y - 3.5, width: 7, height: 7 }));
      root.appendChild(g);
      text(l.sel ? "wave-label sel" : "wave-label", Math.min(l.x + 9, W - 4), l.y + 4, "start", l.text);
    });
    if (!any) {
      text("nodata", L + pw / 2, T + ph / 2, "middle",
        metric === "offset" ? "Chưa có dữ liệu. Cần board gửi cả giờ và ngày (bật Giờ, ngày RTC trong cấu hình)." :
        (metric === "rssi" ? "Chưa đủ dữ liệu để vẽ sóng." : "Chưa có mẫu hợp lệ. Cần board gửi nhiệt độ và độ ẩm."));
    }

    els.waveRead.textContent = "";
    if (hoverX !== null && selHist && hoverX >= L && hoverX <= L + pw) {
      var secAt = ((hoverX - L) / pw - 1) * waveWindow;
      var best = selHist[0];
      selHist.forEach(function (p) { if (Math.abs(p[0] - secAt) < Math.abs(best[0] - secAt)) best = p; });
      root.appendChild(svg("line", { class: "cursor", x1: x(best[0]), x2: x(best[0]), y1: T, y2: T + ph }));
      root.appendChild(svg("rect", { class: "cursor-dot", x: x(best[0]) - 4, y: y(best[1]) - 4, width: 8, height: 8 }));
      els.waveRead.textContent = best[0].toFixed(1) + " s, " + (metric === "rssi" ? minus(best[1]) + " dBm" : (metric === "offset" ? signed(best[1], 2) + " s" : best[1].toFixed(1) + (metric === "temp" ? " °C" : " %")));
    }
  }

  els.wave.addEventListener("mousemove", function (e) {
    hoverX = e.clientX - els.wave.getBoundingClientRect().left;
    renderWave(lastShown, lastNow);
  });
  els.wave.addEventListener("mouseleave", function () { hoverX = null; renderWave(lastShown, lastNow); });
  function segHandler(group, attr, apply) {
    group.addEventListener("click", function (e) {
      var b = e.target.closest("button");
      if (!b) return;
      apply(b.getAttribute(attr));
      Array.prototype.forEach.call(group.querySelectorAll("button"), function (x) { x.setAttribute("aria-pressed", String(x === b)); });
      if (lastState) render(lastState);
    });
  }
  segHandler(els.waveWin, "data-win", function (v) { waveWindow = parseInt(v, 10); });
  segHandler(els.waveMetric, "data-metric", function (v) { metric = v; });
  window.addEventListener("resize", function () { renderWave(lastShown, lastNow); });
  if (location.hash === "#offset") {   // open straight on the RTC offset wave
    metric = "offset";
    Array.prototype.forEach.call(els.waveMetric.querySelectorAll("button"), function (b) {
      b.setAttribute("aria-pressed", String(b.getAttribute("data-metric") === "offset"));
    });
  }

  /* ---- recent packets -------------------------------------------------- */

  function renderLog(d, now) {
    var body = els.log;
    body.textContent = "";
    if (!d || !d.log) return;
    d.log.slice().reverse().forEach(function (p) {
      var tr = el("tr");
      var ts = now + p[0];
      tr.appendChild(el("td", "", clock(ts) + "." + Math.floor((ts % 1) * 10)));
      tr.appendChild(el("td", "num", String(p[1])));
      var f = p[3];
      tr.appendChild(el("td", "num", tempText(f) || "—"));
      tr.appendChild(el("td", "num", humText(f) || "—"));
      tr.appendChild(el("td", "num", timeText(f) || "—"));
      tr.appendChild(el("td", "num", f ? String(f.seq) : "—"));
      body.appendChild(tr);
    });
  }

  /* ---- detail ---------------------------------------------------------- */

  function renderDetail(d, now) {
    els.detail.className = "detail " + (d ? devClass(d) : "");
    if (!d) {
      els.name.textContent = "Chọn một thiết bị";
      els.mac.textContent = "";
      els.time.textContent = "--";
      els.date.textContent = " ";
      els.heroAge.textContent = " ";
      renderDump(null); renderStats(null); renderLog(null, now);
      return;
    }
    var f = d.fields;
    els.name.textContent = shortName(d);
    els.mac.textContent = d.address;
    var tp = tempText(f), hm = humText(f);
    els.time.textContent = d.is_attcard ? (tp ? tp + " °C" : "--") : "--";
    var when = [timeText(f), dateText(f)].filter(Boolean).join(", ");
    els.date.textContent = d.is_attcard
      ? "Độ ẩm " + (hm ? hm + " %" : "--") + (when ? ", giờ board " + when : "")
      : "Không phải board cảm biến";
    els.heroAge.textContent = "cập nhật " + ageText(ageOf(d, now)) + " trước, chu kỳ gói " + (d.interval ? Math.round(d.interval * 1000) + " ms" : "--");
    renderDump(d);
    renderStats(d);
    renderLog(d, now);
  }

  /* ---- main render ----------------------------------------------------- */

  function render(state) {
    lastState = state;
    var now = state.now;
    els.demo.hidden = !state.demo;
    els.alert.hidden = !state.error;
    if (state.error) els.alert.textContent = state.error;

    state.devices.forEach(function (d) {
      if (d.is_attcard && !colorOf.has(d.address)) colorOf.set(d.address, colorOf.size % 3);
    });

    var att = state.devices.filter(function (d) { return d.is_attcard; }).length;
    var others = state.devices.length - att;
    var prefix = paused ? "Đã tạm dừng, " : (state.demo ? "" : (state.error ? "Không quét, " : "Đang quét, "));
    els.status.textContent = prefix + att + " board" + (others ? ", " + others + " thiết bị khác" : "");

    // With text in the search box every device is searched, boards and others alike;
    // without it the "show other devices" checkbox decides as before.
    var shown = state.devices.filter(function (d) {
      return query ? matches(d) : (d.is_attcard || els.others.checked);
    });
    if (query) els.status.textContent += " | tìm \"" + els.search.value.trim() + "\": " + shown.length + " thiết bị";
    shown.sort(function (a, b) {
      var va = sortValue(a, sort.key, now), vb = sortValue(b, sort.key, now);
      var r = va < vb ? -1 : (va > vb ? 1 : 0);
      return sort.dir === "asc" ? r : -r;
    });
    setSortHeaders();

    if (!selected || !shown.some(function (d) { return d.address === selected; })) {
      selected = shown.length ? shown[0].address : null;
    }

    var wanted = new Set(shown.map(function (d) { return d.address; }));
    rowOf.forEach(function (row, address) { if (!wanted.has(address)) { row.tr.remove(); rowOf.delete(address); } });
    shown.forEach(function (d, i) {
      var row = rowOf.get(d.address);
      if (!row) { row = createRow(d); rowOf.set(d.address, row); }
      if (els.rows.children[i] !== row.tr) els.rows.insertBefore(row.tr, els.rows.children[i] || null);
      updateRow(row, d, now);
    });

    els.table.hidden = shown.length === 0;
    els.empty.hidden = shown.length !== 0;
    var title = els.empty.querySelector(".empty-title");
    if (title) {
      if (emptyTitle === null) emptyTitle = title.textContent;
      title.textContent = query ? "Không có thiết bị nào khớp \"" + els.search.value.trim() + "\"." : emptyTitle;
    }
    lastShown = shown; lastNow = now;
    renderWave(shown, now);
    renderDetail(shown.filter(function (d) { return d.address === selected; })[0] || null, now);
  }

  /* ---- controls -------------------------------------------------------- */

  function setPaused(v) {
    paused = v;
    els.pause.setAttribute("aria-pressed", String(v));
    els.pause.textContent = v ? "Tiếp tục" : "Tạm dừng";
    if (lastState) render(lastState);
  }
  els.pause.addEventListener("click", function () { setPaused(!paused); });
  els.clear.addEventListener("click", function () {
    fetch("/api/clear", { method: "POST" }).then(function () { selected = null; });
  });
  els.search.addEventListener("input", function () {
    query = els.search.value.trim().toLowerCase();
    try { localStorage.setItem("nameSearch", els.search.value); } catch (e) { /* storage blocked */ }
    if (lastState) render(lastState);
  });
  els.others.addEventListener("change", function () {
    try { localStorage.setItem("showOthers", els.others.checked ? "1" : "0"); } catch (e) { /* storage blocked */ }
    if (lastState) render(lastState);
  });

  document.addEventListener("keydown", function (e) {
    var tag = (e.target && e.target.tagName) || "";
    if (e.key === " " && tag !== "BUTTON" && tag !== "INPUT") { e.preventDefault(); setPaused(!paused); return; }
    if ((e.key === "ArrowDown" || e.key === "ArrowUp") && tag !== "INPUT") {
      var order = Array.prototype.map.call(els.rows.children, function (tr) { return tr.getAttribute("data-address"); });
      var i = order.indexOf(selected);
      if (i < 0) return;
      var next = order[Math.max(0, Math.min(order.length - 1, i + (e.key === "ArrowDown" ? 1 : -1)))];
      e.preventDefault();
      select(next);
      var row = rowOf.get(next);
      if (row) row.tr.focus();
    }
  });

  /* ---- polling --------------------------------------------------------- */

  function poll() {
    fetch("/api/state", { cache: "no-store" })
      .then(function (r) { if (!r.ok) throw new Error(r.status); return r.json(); })
      .then(function (state) {
        if (paused) { lastState = state; return; }
        render(state);
      })
      .catch(function () {
        els.alert.hidden = false;
        els.alert.textContent = "Mất kết nối với ble_scan.py. Chạy lại chương trình rồi tải lại trang.";
        els.status.textContent = "Không có dữ liệu";
      })
      .then(function () { setTimeout(poll, POLL_MS); });
  }
  poll();
})();

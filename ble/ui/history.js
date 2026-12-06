(function () {
  "use strict";

  // Phân tích dữ liệu đã lưu: đọc /api/history (tổng hợp bảng adv của sensor.db): đồ thị đường theo thời gian và cột trung bình theo giờ.
  var POLL_MS = 4000;
  var SVG_NS = "http://www.w3.org/2000/svg";
  var $ = function (id) { return document.getElementById(id); };
  var svg = $("hist"), read = $("hist-read"), list = $("hist-dev"), seg = $("hist-mode");
  var data = null;
  var mode = "temp";

  function el(name, attrs, text) {
    var n = document.createElementNS(SVG_NS, name);
    for (var k in attrs) n.setAttribute(k, attrs[k]);
    if (text !== undefined) n.textContent = text;
    return n;
  }

  function minus(v) { return String(v).replace("-", "−"); }

  function isTemp() { return mode === "temp" || mode === "hourtemp"; }
  function unit() { return isTemp() ? "°C" : "%"; }

  /* series: [{ label, v }] with v = null for "no data" */
  function series() {
    if (mode === "temp" || mode === "hum") {
      return (data.recent || []).map(function (r) { return { label: r.t, v: isTemp() ? r.temp : r.hum }; });
    }
    return (data.by_hour || []).map(function (h, i) { return { label: String(i), v: isTemp() ? h.temp : h.hum }; });
  }

  function draw() {
    var box = svg.getBoundingClientRect();
    var W = Math.max(box.width, 200), H = Math.max(box.height, 120);
    var L = 40, T = 22, B = 26, R = 10, pw = W - L - R, ph = H - T - B;
    var items = data ? series() : [];
    var vals = items.map(function (b) { return b.v; }).filter(function (v) { return v !== null; });
    var bar = mode === "hourtemp" || mode === "hourhum";
    var i;
    while (svg.firstChild) svg.removeChild(svg.firstChild);
    svg.setAttribute("viewBox", "0 0 " + W + " " + H);
    if (!vals.length) {
      svg.appendChild(el("text", { x: W / 2, y: H / 2, "text-anchor": "middle", "class": "al" },
        "Chưa có gói nào trong cơ sở dữ liệu. Chạy quét để lưu dữ liệu."));
      return;
    }
    var lo = bar ? 0 : Math.min.apply(null, vals), hi = Math.max.apply(null, vals);
    if (!bar) { var pad = (hi - lo) * 0.15 + 0.5; lo -= pad; hi += pad; }
    var span = Math.max(hi - lo, 1);
    for (i = 0; i <= 4; i++) {
      var y = T + ph - ph * i / 4;
      svg.appendChild(el("line", { x1: L, x2: L + pw, y1: y, y2: y, "class": "gl" }));
      svg.appendChild(el("text", { x: L - 6, y: y + 4, "text-anchor": "end", "class": "al" }, (lo + span * i / 4).toFixed(1)));
    }
    var slot = pw / items.length;
    if (bar) {
      var bw = Math.min(slot * 0.62, 56);
      items.forEach(function (b, k) {
        var x = L + slot * k + (slot - bw) / 2;
        if (b.v !== null) {
          var h = ph * (b.v - lo) / span;
          svg.appendChild(el("rect", { x: x, y: T + ph - h, width: bw, height: h, "class": "hbar" }));
        }
        if (k % 3 === 0) svg.appendChild(el("text", { x: L + slot * k + slot / 2, y: H - 8, "text-anchor": "middle", "class": "al" }, b.label));
      });
    } else {
      var pts = [];
      items.forEach(function (b, k) {
        if (b.v === null) return;
        pts.push((L + slot * (k + 0.5)).toFixed(1) + "," + (T + ph - ph * (b.v - lo) / span).toFixed(1));
      });
      svg.appendChild(el("polyline", { points: pts.join(" "), "class": "hline" }));
      svg.appendChild(el("text", { x: L, y: H - 8, "text-anchor": "start", "class": "al" }, "cũ"));
      svg.appendChild(el("text", { x: L + pw, y: H - 8, "text-anchor": "end", "class": "al" }, "mới"));
    }
    svg.appendChild(el("line", { x1: L, x2: L, y1: T, y2: T + ph, "class": "ax" }));
    svg.appendChild(el("line", { x1: L, x2: L + pw, y1: T + ph, y2: T + ph, "class": "ax" }));
    svg.appendChild(el("text", { x: L - 6, y: T - 10, "text-anchor": "end", "class": "al" }, unit()));
  }

  function summary() {
    list.textContent = "";
    if (!data || !data.total) { read.textContent = ""; return; }
    function range(r, u) { return r ? r.min.toFixed(1) + " đến " + r.max.toFixed(1) + " " + u + ", trung bình " + r.avg.toFixed(1) : "chưa có"; }
    read.textContent = data.total + " gói, " + data.devices + " board. Gần nhất " + data.last;
    [["Nhiệt độ: ", range(data.temp, "°C")], ["Độ ẩm: ", range(data.hum, "%")]].forEach(function (p) {
      var li = document.createElement("li");
      li.textContent = p[0] + p[1];
      list.appendChild(li);
    });
    (data.by_device || []).forEach(function (d) {
      var li = document.createElement("li");
      li.textContent = d.address + ": " + d.count + " gói, RSSI trung bình " + minus(d.avg) +
        " dBm (từ " + minus(d.min) + " đến " + minus(d.max) + ")";
      list.appendChild(li);
    });
  }

  function poll() {
    fetch("/api/history", { cache: "no-store" })
      .then(function (r) { return r.json(); })
      .then(function (d) { data = d; summary(); draw(); })
      .catch(function () {});
  }

  seg.addEventListener("click", function (e) {
    var b = e.target.closest("button");
    if (!b) return;
    mode = b.getAttribute("data-mode");
    Array.prototype.forEach.call(seg.children, function (c) {
      c.setAttribute("aria-pressed", c === b ? "true" : "false");
    });
    draw();
  });
  window.addEventListener("resize", draw);
  poll();
  setInterval(poll, POLL_MS);
})();

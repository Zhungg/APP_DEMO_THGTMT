(function () {
  "use strict";

  // Phân tích dữ liệu đã lưu: đọc /api/history (tổng hợp bảng adv của attendance.db) và vẽ biểu đồ cột.
  var POLL_MS = 4000;
  var SVG_NS = "http://www.w3.org/2000/svg";
  var $ = function (id) { return document.getElementById(id); };
  var svg = $("hist"), read = $("hist-read"), list = $("hist-dev"), seg = $("hist-mode");
  var data = null;
  var mode = "uid";

  function el(name, attrs, text) {
    var n = document.createElementNS(SVG_NS, name);
    for (var k in attrs) n.setAttribute(k, attrs[k]);
    if (text !== undefined) n.textContent = text;
    return n;
  }

  function minus(v) { return String(v).replace("-", "−"); }

  function bars() {
    if (mode === "uid") {
      return (data.by_uid || []).map(function (r) { return { label: r.uid, count: r.count }; });
    }
    return (data.by_hour || []).map(function (c, h) { return { label: String(h), count: c }; });
  }

  function draw() {
    var box = svg.getBoundingClientRect();
    var W = Math.max(box.width, 200), H = Math.max(box.height, 120);
    var L = 34, T = 12, B = 26, R = 10, pw = W - L - R, ph = H - T - B;
    var items = data ? bars() : [];
    var max = 0, i;
    while (svg.firstChild) svg.removeChild(svg.firstChild);
    svg.setAttribute("viewBox", "0 0 " + W + " " + H);
    items.forEach(function (b) { if (b.count > max) max = b.count; });
    if (!max) {
      svg.appendChild(el("text", { x: W / 2, y: H / 2, "text-anchor": "middle", "class": "al" },
        "Chưa có gói nào trong cơ sở dữ liệu. Chạy quét và quẹt thẻ."));
      return;
    }
    var step = Math.max(1, Math.ceil(max / 4)), top = Math.ceil(max / step) * step;
    for (i = 0; i <= top; i += step) {
      var y = T + ph - ph * i / top;
      svg.appendChild(el("line", { x1: L, x2: L + pw, y1: y, y2: y, "class": "gl" }));
      svg.appendChild(el("text", { x: L - 6, y: y + 4, "text-anchor": "end", "class": "al" }, i));
    }
    var slot = pw / items.length, bw = Math.min(slot * 0.62, 56);
    items.forEach(function (b, k) {
      var x = L + slot * k + (slot - bw) / 2, h = ph * b.count / top;
      if (b.count) {
        svg.appendChild(el("rect", { x: x, y: T + ph - h, width: bw, height: h, "class": "hbar" }));
        if (items.length <= 8) {
          svg.appendChild(el("text", { x: x + bw / 2, y: T + ph - h - 4, "text-anchor": "middle", "class": "hval" }, b.count));
        }
      }
      if (mode === "uid" || k % 3 === 0) {
        svg.appendChild(el("text", { x: L + slot * k + slot / 2, y: H - 8, "text-anchor": "middle", "class": "al" }, b.label));
      }
    });
    svg.appendChild(el("line", { x1: L, x2: L, y1: T, y2: T + ph, "class": "ax" }));
    svg.appendChild(el("line", { x1: L, x2: L + pw, y1: T + ph, y2: T + ph, "class": "ax" }));
  }

  function summary() {
    list.textContent = "";
    if (!data || !data.total) { read.textContent = ""; return; }
    read.textContent = data.total + " gói, " + data.uids + " thẻ, " + data.devices + " board. Gần nhất " + data.last;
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

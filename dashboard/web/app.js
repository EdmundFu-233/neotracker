"use strict";
const $ = (selector) => document.querySelector(selector);
const all = (selector) => [...document.querySelectorAll(selector)];
let en = false;
try {
  en = localStorage.getItem("language") === "en";
} catch {}
let data,
  failed = false,
  hours = 1,
  timer;
const t = (cn, english) => (en ? english : cn);
const fmt = (value) => (value == null ? "—" : value.toLocaleString("en-US"));
const clock = (seconds) => new Date(seconds * 1000).toTimeString().slice(0, 5);
const icons = {
  clock: "M12 7v5l3 2 M22 12a10 10 0 1 1-20 0 10 10 0 1 1 20 0",
  refresh:
    "M20 10a8 8 0 0 0-14-4L3 9m0-6v6h6 M4 14a8 8 0 0 0 14 4l3-3m0 6v-6h-6",
  torrents: "M12 2 2 7l10 5 10-5zM2 12l10 5 10-5M2 17l10 5 10-5",
  peers:
    "M15 21v-2a5 5 0 0 0-5-5H7a5 5 0 0 0-5 5v2M12.5 7a4 4 0 1 1-8 0 4 4 0 1 1 8 0M16 3a4 4 0 0 1 0 8M17 14q5 1 5 7",
  done: "M12 2v12m-5-5 5 5 5-5M3 15v4q0 2 2 2h14q2 0 2-2v-4",
  activity: "M2 12h5l3-9 4 18 3-9h5",
  copy: "M9 9h12v12H9zM5 15H3V3h12v2",
};
const icon = (name) =>
  '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.8" aria-hidden="true"><path d="' +
  icons[name] +
  '"/></svg>';
all("[data-icon]").forEach((i) => (i.innerHTML = icon(i.dataset.icon)));
all("[data-en]").forEach((el) => (el.dataset.cn = el.textContent));
$("#lang").onclick = () => {
  en = !en;
  try {
    localStorage.setItem("language", en ? "en" : "zh");
  } catch {}
  render();
};
all(".tabs button").forEach(
  (btn) =>
    (btn.onclick = () => {
      hours = parseInt(btn.textContent);
      all(".tabs button").forEach((b) =>
        b.setAttribute("aria-pressed", b === btn),
      );
      draw();
    }),
);

function cards(s) {
  const list = [
    [
      "torrents",
      t("种子总数", "Torrents"),
      s?.Torrents,
      t("当前追踪", "Tracked now"),
      (p) => p[3],
    ],
    [
      "peers",
      t("在线节点", "Peers"),
      s?.Peers,
      t("做种与下载", "All peers"),
      (p) => p[1] + p[2],
    ],
    [
      "done",
      t("完成下载", "Completions"),
      s?.Completed,
      t("累计完成事件", "Since start"),
      (p) => p[4],
    ],
    [
      "activity",
      "Announce",
      s && s.TCP + s.UDP,
      t("累计成功上报", "Since start"),
      (p) => p[5],
    ],
  ];
  $(".metrics").innerHTML = list
    .map(([name, title, value, desc, get]) => {
      const points = data?.History[1] || [];
      const values = points.map(get);
      const min = Math.min(...values),
        range = Math.max(...values) - min;
      const path = values
        .map((v, i) => {
          const gap =
            !i ||
            points[i][0] - points[i - 1][0] >
              Math.max(20, data.Interval) * 2 + 8;
          return (
            (gap ? "M" : "L") +
            (i * 100) / (values.length - 1) +
            " " +
            (range ? 28 - (24 * (v - min)) / range : 16)
          );
        })
        .join(" ");
      const spark =
        values.length > 1 && fmt(value).length < 15
          ? '<svg aria-hidden="true" viewBox="0 0 100 32" preserveAspectRatio="none"><path d="' +
            path +
            '" stroke="currentColor" stroke-width="2" fill="none"/></svg>'
          : "";
      return (
        '<article><div class="label"><i>' +
        icon(name) +
        "</i>" +
        title +
        "</div><b>" +
        fmt(value) +
        "</b><small>" +
        desc +
        "</small>" +
        spark +
        "</article>"
      );
    })
    .join("");
}

function addresses() {
  const urls = data?.Announce || [];
  $("#addresses").hidden = !urls.length;
  $("#links").replaceChildren();
  for (const url of urls) {
    const row = document.createElement("div"),
      code = document.createElement("code"),
      button = document.createElement("button");
    row.className = "endpoint";
    code.textContent = url;
    button.innerHTML = "<i>" + icon("copy") + "</i>";
    button.title = t("复制地址", "Copy address");
    button.onclick = async () => {
      try {
        await navigator.clipboard.writeText(url);
        button.textContent = t("已复制", "Copied");
      } catch {
        window.getSelection().selectAllChildren(code);
        button.textContent = t("请手动复制", "Copy manually");
      }
      setTimeout(
        () => (button.innerHTML = "<i>" + icon("copy") + "</i>"),
        2000,
      );
    };
    row.append(code, button);
    $("#links").append(row);
  }
}
function render() {
  document.documentElement.lang = en ? "en" : "zh-CN";
  all("[data-en]").forEach(
    (el) => (el.textContent = en ? el.dataset.en : el.dataset.cn),
  );
  document.title = "opentracker · " + $("h1").textContent;
  $("#lang").textContent = en ? "中文" : "English";
  const s = data?.Stats,
    online = data?.Online && !failed;
  const badge = $("#badge");
  badge.classList.toggle("live", !!online);
  badge.textContent = online
    ? t("统计在线", "Stats online")
    : !failed && !data
      ? t("连接中", "Loading")
      : t("数据中断", "Unavailable");
  $("#notice").hidden = !!online || (!failed && !data);
  $("#notice").textContent = s
    ? t(
        "暂时无法刷新，以下为最后一次成功采集的数据。",
        "Updates unavailable. Showing the last successful sample.",
      )
    : t(
        "尚未获取统计数据，将自动重试。",
        "Waiting for tracker statistics. Retrying automatically.",
      );
  const u = s?.Uptime;
  $("#uptime").textContent = s
    ? Math.floor(u / 86400) +
      t(" 天 ", "d ") +
      Math.floor((u / 3600) % 24) +
      t(" 时 ", "h ") +
      Math.floor((u / 60) % 60) +
      t(" 分", "m")
    : "—";
  $("#updated").textContent = s
    ? new Date(data.Updated * 1000).toLocaleString(en ? "en-GB" : "zh-CN", {
        month: "2-digit",
        day: "2-digit",
        hour: "2-digit",
        minute: "2-digit",
        second: "2-digit",
        hour12: false,
      })
    : "—";
  cards(s);
  const pct = s?.Peers ? (100 * s.Seeds) / s.Peers : 0;
  $("#track").setAttribute("opacity", s?.Peers ? 1 : 0);
  $("#share").setAttribute("stroke-dasharray", pct + " 100");
  $("#ratio").textContent = $("#seedPct").textContent = s?.Peers
    ? pct.toFixed(1) + "%"
    : "—";
  $("#leechPct").textContent = s?.Peers ? (100 - pct).toFixed(1) + "%" : "—";
  $("#seedCount").textContent = fmt(s?.Seeds);
  $("#leechCount").textContent = fmt(s && s.Peers - s.Seeds);
  all("td").forEach((cell) => (cell.textContent = fmt(s?.[cell.id])));
  addresses();
  draw();
}

const canvas = $("canvas"),
  tip = $("output");
function draw(pointer) {
  const points = data?.History[hours] || [];
  const w = canvas.clientWidth,
    h = canvas.clientHeight,
    scale = Math.min(devicePixelRatio, 2);
  canvas.width = w * scale;
  canvas.height = h * scale;
  const ctx = canvas.getContext("2d");
  ctx.scale(scale, scale);
  ctx.font = "11px system-ui";
  const max = Math.max(4, ...points.flatMap((p) => p.slice(1, 3)));
  const unit = 10 ** Math.floor(Math.log10(max / 4));
  const top = 4 * unit * Math.ceil(max / (4 * unit));
  const label = Intl.NumberFormat("en", {
    notation: "compact",
    maximumFractionDigits: 2,
  }).format;
  const left =
      Math.max(
        ...[1, 2, 3, 4].map((i) => ctx.measureText(label((top * i) / 4)).width),
      ) + 12,
    right = w - 18,
    bottom = h - 28;
  const end = points.at(-1)?.[0] || Date.now() / 1000,
    start = end - hours * 3600;
  const x = (p) => left + ((p[0] - start) / (end - start)) * (right - left);
  const y = (v) => bottom - ((bottom - 10) * v) / top;
  ctx.fillStyle = "#64768c";
  ctx.textAlign = "right";
  for (let i = 0; i <= 4; i++) {
    const n = (i * top) / 4;
    ctx.fillText(label(n), left - 10, y(n) + 4);
    ctx.strokeStyle = "#e3eaf2";
    ctx.setLineDash([4, 4]);
    ctx.beginPath();
    ctx.moveTo(left, y(n));
    ctx.lineTo(right, y(n));
    ctx.stroke();
  }
  ctx.setLineDash([]);
  const ticks = w < 480 ? 3 : 6;
  ctx.textAlign = "center";
  for (let i = 0; i <= ticks; i++)
    ctx.fillText(
      clock(start + (i * (end - start)) / ticks),
      left + ((right - left) * i) / ticks,
      h - 4,
    );
  $("#empty").textContent =
    points.length > 1
      ? ""
      : points.length
        ? t("等待下一次采样", "Waiting for next sample")
        : t("暂无历史数据", "No history yet");
  tip.hidden = true;
  if (!points.length) return;
  const groups = [];
  points.forEach((p, i) => {
    if (
      !i ||
      p[0] - points[i - 1][0] > Math.max(hours * 20, data.Interval) * 2 + 8
    )
      groups.push([]);
    groups.at(-1).push(p);
  });
  for (const k of [1, 2]) {
    const color = k === 1 ? "#0ab39c" : "#6279ed";
    ctx.strokeStyle = color;
    ctx.lineWidth = 2.3;
    ctx.lineJoin = "round";
    const fill = ctx.createLinearGradient(0, 0, 0, bottom);
    fill.addColorStop(0, color + "44");
    fill.addColorStop(1, color + "04");
    for (const group of groups) {
      ctx.beginPath();
      for (const p of group) ctx.lineTo(x(p), y(p[k]));
      ctx.stroke();
      const last = group.at(-1);
      ctx.lineTo(x(last), bottom);
      ctx.lineTo(x(group[0]), bottom);
      ctx.fillStyle = fill;
      ctx.fill();
      ctx.beginPath();
      ctx.arc(x(last), y(last[k]), 3, 0, Math.PI * 2);
      ctx.fillStyle = color;
      ctx.fill();
    }
  }
  if (typeof pointer !== "number") return;
  const p = points.reduce((a, b) =>
    Math.abs(x(a) - pointer) < Math.abs(x(b) - pointer) ? a : b,
  );
  ctx.strokeStyle = "#8291a8";
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(x(p), 10);
  ctx.lineTo(x(p), bottom);
  ctx.stroke();
  tip.textContent =
    clock(p[0]) +
    "\n" +
    t("做种节点", "Seeders") +
    "   " +
    fmt(p[1]) +
    "\n" +
    t("下载节点", "Leechers") +
    "   " +
    fmt(p[2]);
  tip.hidden = false;
  tip.style.left = Math.max(0, Math.min(w - tip.offsetWidth, x(p) + 10)) + "px";
}
canvas.onpointermove = (e) => draw(e.offsetX);
canvas.onpointerleave = () => draw();
new ResizeObserver(() => draw()).observe(canvas);
let loading = false;
async function refresh() {
  clearTimeout(timer);
  if (document.hidden || loading) return;
  loading = true;
  try {
    const response = await fetch("/api/status", {
      signal: AbortSignal.timeout(8000),
    });
    if (!response.ok) throw Error();
    const result = await response.json();
    if (!result.History || !result.Interval) throw Error();
    data = result;
    failed = false;
  } catch {
    failed = true;
  }
  loading = false;
  render();
  timer = setTimeout(refresh, (failed ? 15 : data.Interval) * 1000);
}
document.addEventListener("visibilitychange", refresh);
render();
refresh();

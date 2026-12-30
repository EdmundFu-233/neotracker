"use strict";
let data,
  failed = false,
  hours = 1,
  timer;
const fmt = (value) => (value == null ? "—" : value.toLocaleString("en-US"));
const clock = (seconds) => new Date(seconds * 1000).toTimeString().slice(0, 5);
function tabs(selector, pick) {
  const buttons = all(selector + " button");
  buttons.forEach(
    (btn, i) =>
      (btn.onclick = () => {
        buttons.forEach((b) => b.setAttribute("aria-pressed", b === btn));
        pick(btn, i);
      }),
  );
}
tabs("#period", (btn) => {
  hours = parseInt(btn.textContent);
  draw();
});
let byAnnounces = false;
tabs("#basis", (btn, i) => {
  byAnnounces = i === 1;
  audience(data?.Stats, data?.Stats && data.Audience);
});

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
  const points = data?.History[1] || [];
  const covered = points.length > 1 ? points.at(-1)[0] - points[0][0] : 0;
  $(".metrics").innerHTML = list
    .map(([name, title, value, desc, get], k) => {
      const values = points.map(get);
      const min = Math.min(...values),
        range = Math.max(...values) - min;
      const x = (i) => (i * 100) / (values.length - 1);
      let line = "",
        area = "";
      values.forEach((v, i) => {
        const at =
          x(i).toFixed(2) + " " + (range ? 34 - (28 * (v - min)) / range : 20).toFixed(2);
        const gap =
          !i ||
          points[i][0] - points[i - 1][0] >
            Math.max(20, data.Interval) * 2 + 8;
        if (gap && i) area += "V40Z";
        line += (gap ? "M" : "L") + at;
        area += gap ? "M" + x(i).toFixed(2) + " 40L" + at : "L" + at;
      });
      const spark = covered
        ? '<svg aria-hidden="true" viewBox="0 0 100 40" preserveAspectRatio="none"><path d="' +
          area +
          'V40Z" fill="currentColor" opacity=".1"/><path d="' +
          line +
          '" stroke="currentColor" stroke-width="2" fill="none" vector-effect="non-scaling-stroke"/></svg>'
        : "";
      // Shares for what goes up and down, numbers for what only counts up
      const gained = covered ? values.at(-1) - values[0] : 0;
      const change =
        k < 2
          ? values[0] && decimals((100 * gained) / values[0], 1) + "%"
          : gained > 0 && fmt(gained);
      return (
        '<article><div class="label"><i>' +
        icon(name) +
        "</i>" +
        title +
        "</div><b>" +
        fmt(value) +
        "</b><small>" +
        (covered && change
          ? "<em>" +
            (gained > 0 ? "+" : "") +
            change +
            "</em> " +
            t("最近 ", "last ") +
            duration(covered)
          : desc) +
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
    button.onclick = () => copy(button, url, code);
    row.append(code, button);
    $("#links").append(row);
  }
}

// ---------------------------------------------------------------- internals
const decimals = (value, digits) =>
  value.toLocaleString("en-US", { maximumFractionDigits: digits });
const rate = (value) =>
  value == null ? "—" : decimals(value, value < 100 ? 1 : 0);
const percent = (value) => decimals(value, 1) + "%";
function span(ns) {
  if (ns == null) return "—";
  if (ns < 1000) return decimals(ns, 0) + " ns";
  if (ns < 1e6) return decimals(ns / 1e3, ns < 1e5 ? 1 : 0) + " µs";
  if (ns < 1e9) return decimals(ns / 1e6, ns < 1e8 ? 1 : 0) + " ms";
  return decimals(ns / 1e9, 1) + " s";
}
function duration(seconds) {
  if (seconds < 60) return seconds + t(" 秒", " s");
  if (seconds < 3600) return decimals(seconds / 60, 0) + t(" 分钟", " min");
  return decimals(seconds / 3600, 1) + t(" 小时", " h");
}
function bytes(value) {
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let i = 0;
  while (value >= 1024 && i < 4) {
    value /= 1024;
    i++;
  }
  return decimals(value, value < 100 ? 1 : 0) + " " + units[i];
}
const bits = (value) =>
  value < 1e6
    ? decimals(value / 1e3, 1) + " kbit/s"
    : decimals(value / 1e6, 1) + " Mbit/s";
const element = (tag, text, className) => {
  const el = document.createElement(tag);
  if (text != null) el.textContent = text;
  if (className) el.className = className;
  return el;
};
const list = (selector, rows) =>
  $(selector).replaceChildren(
    ...rows
      .filter((row) => row && row[1] != null)
      .map(([name, value]) => {
        const row = element("div");
        row.append(element("dt", name), element("dd", value));
        return row;
      }),
  );
function svg(tag, attributes, text) {
  const el = document.createElementNS("http://www.w3.org/2000/svg", tag);
  for (const key in attributes) el.setAttribute(key, attributes[key]);
  if (text != null) el.textContent = text;
  return el;
}
// Labels are drawn under every step-th bar, and hovering tells the exact count
function bars(selector, values, name, step) {
  const total = values.reduce((a, b) => a + b, 0);
  if (!total) {
    $(selector).replaceChildren(
      element("p", t("暂无数据", "Nothing yet"), "none"),
    );
    return;
  }
  const width = 480,
    slot = width / values.length,
    max = Math.max(...values);
  const root = svg("svg", { viewBox: "0 0 480 132", role: "img" });
  values.forEach((value, i) => {
    const height = value ? Math.max(2, (100 * value) / max) : 0;
    const group = svg("g", {});
    group.append(
      svg("title", {}, name(i) + ": " + fmt(value) + " (" + percent((100 * value) / total) + ")"),
      svg("rect", { x: i * slot, y: 0, width: slot, height: 110, fill: "transparent" }),
      svg("rect", {
        x: i * slot + slot * 0.12,
        y: 110 - height,
        width: slot * 0.76,
        height,
        rx: Math.min(3, slot * 0.2),
        class: "bar",
      }),
    );
    if (i % step === 0)
      group.append(
        i === values.length - 1 && step > 1
          ? svg("text", { x: width, y: 126, "text-anchor": "end" }, name(i, true))
          : svg("text", { x: (i + 0.5) * slot, y: 126, "text-anchor": "middle" }, name(i, true)),
      );
    root.append(group);
  });
  root.append(svg("line", { x1: 0, x2: width, y1: 110.5, y2: 110.5, class: "axis" }));
  $(selector).replaceChildren(root);
}
function meters(selector, rows) {
  $(selector).replaceChildren(
    ...rows.map(([name, value, text, second]) => {
      const row = element("div");
      const bar = svg("svg", { viewBox: "0 0 100 8", preserveAspectRatio: "none", "aria-hidden": "true" });
      bar.append(
        svg("rect", { width: 100, height: 8, class: "rail" }),
        svg("rect", { width: Math.min(100, value), height: 8, class: "bar" }),
      );
      if (second)
        bar.append(svg("rect", { width: Math.min(100, second), height: 8, class: "soft" }));
      row.append(element("span", name), bar, element("b", text));
      return row;
    }),
  );
}
// Upper bound of the histogram slot the given share of requests stays below
function quantile(slots, share) {
  const total = slots.reduce((a, b) => a + b, 0);
  let seen = 0;
  for (let i = 0; total && i < slots.length; i++)
    if ((seen += slots[i]) >= total * share)
      return i === slots.length - 1
        ? "> " + span(1024 * 2 ** (i - 1))
        : "< " + span(1024 * 2 ** i);
  return "—";
}

function internals(s, r) {
  const run = s?.Runtime;
  $("#runtime").hidden = !run;
  if (!run) return;
  $("#window").textContent = r
    ? t("速率取最近 ", "Rates over the last ") +
      duration(Math.round(r.Seconds)) +
      t("的平均值", "")
    : "";
  const cpu = r && r.CPUUser + r.CPUSystem;
  $("#tiles").replaceChildren(
    ...[
      [
        t("UDP 请求", "UDP requests"),
        rate(r?.Datagrams) + " /s",
        "announce " + rate(r?.Announces) + " /s",
      ],
      [
        t("单请求均摊耗时", "Time per request"),
        r?.HandleNS == null ? "—" : span(r.HandleNS + r.SendNS),
        t("处理 ", "handling ") +
          span(r?.HandleNS) +
          t("，发送 ", ", sending ") +
          span(r?.SendNS),
      ],
      [
        t("P99 整批耗时", "P99 whole batch"),
        quantile(r?.Latency || [], 0.99),
        "P50 " + quantile(r?.Latency || [], 0.5),
      ],
      [
        t("平均批量", "Mean batch"),
        r?.BatchSize == null ? "—" : decimals(r.BatchSize, 2),
        t("每次系统调用，上限 ", "per system call, up to ") +
          run.UDP.BatchLimit,
      ],
      [
        t("Tracker CPU", "Tracker CPU"),
        r ? percent(cpu) : "—",
        r
          ? t("单核占比，内核态 ", "of one core, kernel ") +
            percent(r.CPUSystem)
          : "",
      ],
      [
        t("内存峰值", "Peak memory"),
        bytes(run.Process.PeakRSSKiB * 1024),
        s.Peers
          ? t("每节点约 ", "about ") +
            bytes((run.Process.PeakRSSKiB * 1024) / s.Peers) +
            t("", " per peer")
          : "",
      ],
    ].map(([title, value, note]) => {
      const tile = element("section");
      tile.append(
        element("span", title),
        element("b", value),
        element("small", note),
      );
      return tile;
    }),
  );
  const last = run.UDP.Latency.length - 1;
  bars(
    "#latency",
    r?.Latency || [],
    (i, short) => {
      const text = span(1000 * 2 ** (i === last ? i - 1 : i));
      return i === last
        ? "≥ " + text
        : short
          ? text
          : t("小于约 ", "below about ") + text;
    },
    3,
  );
  bars(
    "#batch",
    r?.Batch || [],
    (i) => {
      const from = 2 ** i,
        to = Math.min(2 * from - 1, run.UDP.BatchLimit);
      return from >= to ? String(from) : from + "–" + to;
    },
    1,
  );
  bars(
    "#renew",
    s.Renew || [],
    (i, short) => (short ? String(i) : i + t(" 分钟", " min")),
    5,
  );
  const served = (run.Workers || []).reduce((sum, w) => sum + w.Requests, 0);
  meters(
    "#workers",
    (run.Workers || []).map((w, i) => {
      const share = served ? (100 * w.Requests) / served : 0;
      return [
        "#" + (i + 1),
        share,
        percent(share) + " · " + span(w.Requests ? w.BusyNS / w.Requests : 0),
      ];
    }),
  );
  const timers = run.Timers;
  list("#timers", [
    [
      t("建议上报间隔", "Announce interval"),
      duration(timers.AnnounceInterval) +
        " ± " +
        duration(timers.AnnounceJitter),
    ],
    [t("节点过期", "Peer timeout"), duration(timers.PeerTimeout)],
    [t("种子过期", "Torrent timeout"), duration(timers.TorrentTimeout)],
    [
      t("当前连接 ID 已使用", "Connection ID age"),
      duration(timers.ConnectionIDAge) +
        t("（每小时轮换）", " (replaced hourly)"),
    ],
    [t("完整清理一轮", "Full cleaning sweep"), duration(timers.CleanSweep)],
    [
      t("清理线程唤醒周期", "Cleaner wakes every"),
      span(timers.CleanSleepUS * 1000),
    ],
    [t("事件机制", "Event mechanism"), run.Events],
    ...(run.Process.Seconds != null && run.Process.Seconds < s.Uptime - 1
      ? [
          [
            t("上次重启，数据已保留", "Last restart, data kept"),
            duration(run.Process.Seconds) + t("前", " ago"),
          ],
        ]
      : []),
    [t("线程切换", "Context switches"), r && rate(r.Switches) + " /s"],
    [t("缺页", "Page faults"), r && rate(r.Faults) + " /s"],
  ]);
  const b = run.Buckets,
    c = run.Cleaner;
  list("#table", [
    [
      t("分桶数", "Buckets"),
      fmt(b.Count) + " (2^" + Math.round(Math.log2(b.Count)) + ")",
    ],
    [
      t("每桶种子，平均 / 最多", "Torrents per bucket, mean / max"),
      decimals(s.Torrents / b.Count, 2) + " / " + fmt(b.Largest),
    ],
    [t("空桶", "Empty buckets"), percent((100 * b.Empty) / b.Count)],
    [t("遇到锁占用", "Lock found taken"), fmt(b.Stalls)],
    [
      t("等锁，平均 / 最长", "Lock wait, mean / longest"),
      b.Stalls
        ? span(b.StallNS / b.Stalls) + " / " + span(b.StallLongestNS)
        : "—",
    ],
    [t("已完成清理", "Sweeps completed"), fmt(c.Sweeps)],
    [
      t("上一轮实际耗时", "Work in the last sweep"),
      c.Sweeps ? span(c.BusyNS) : "—",
    ],
    [
      t("清理时单桶最长耗时", "Longest on one bucket"),
      c.Sweeps ? span(c.LongestLockNS) : "—",
    ],
    [
      t("过期节点 / 种子", "Expired peers / torrents"),
      fmt(c.ExpiredPeers) + " / " + fmt(c.ExpiredTorrents),
    ],
  ]);
  const checked = s.Mismatch + s.UDP + s.UDPScrape;
  list("#replies", [
    [
      t("连接 ID 被拒率，最近 / 累计", "Rejected for connection ID, now / total"),
      (r?.Rejected == null ? "—" : percent(r.Rejected)) +
        " / " +
        (checked ? percent((100 * s.Mismatch) / checked) : "—"),
    ],
    [t("连接 ID 被拒次数", "Connection IDs rejected"), fmt(s.Mismatch)],
    [t("发送失败的回复", "Replies not sent"), fmt(run.UDP.Unsent)],
  ]);
}

// ----------------------------------------------------------------- audience
const flag = (code) =>
  String.fromCodePoint(...[...code].map((c) => 0x1f1a5 + c.charCodeAt(0)));
function placeName(code) {
  try {
    return new Intl.DisplayNames([en ? "en" : "zh-CN"], { type: "region" }).of(
      code,
    );
  } catch {
    return code;
  }
}
// Bars are relative to the first entry, the figures are shares of the total
function ranking(selector, entries, total) {
  const most = Math.max(1, ...entries.map((entry) => entry[2]));
  $(selector).replaceChildren(
    ...entries.map(([mark, name, count]) => {
      const row = element("li");
      const bar = svg("svg", { "aria-hidden": "true" });
      bar.append(
        svg("rect", { width: "100%", height: "100%", class: "rail" }),
        svg("rect", {
          width: (100 * count) / most + "%",
          height: "100%",
          rx: 4,
          class: "bar",
        }),
      );
      const label = element("span", name);
      if (mark) {
        const sign = element("i", mark);
        sign.setAttribute("aria-hidden", "true");
        label.prepend(sign);
      }
      row.append(label, bar, element("b", percent((100 * count) / total)));
      return row;
    }),
  );
}
function audience(s, a) {
  const points = data?.History[24] || [];
  const long = points.length > 1;
  $("#audience").hidden = !a && !long;
  if ($("#audience").hidden) return;
  // Every network once, or every announce
  const n = !byAnnounces && a?.Networks;
  const whole = n ? n.V4 + n.V6 : a?.Samples,
    v6 = a && (100 * (n || a).V6) / whole;
  const peers = (p) => p[1] + p[2];
  const peak = points.reduce((x, y) => (peers(y) > peers(x) ? y : x));
  const low = points.reduce((x, y) => (peers(y) < peers(x) ? y : x));
  // A restarted tracker counts from zero again
  const gained = (k) =>
    points.reduce(
      (sum, p, i) =>
        sum + (i ? (p[k] >= points[i - 1][k] ? p[k] - points[i - 1][k] : p[k]) : 0),
      0,
    );
  const covered = points.at(-1)[0] - points[0][0];
  const within = t("最近 ", "last ") + duration(covered);
  $("#facts").replaceChildren(
    ...[
      a?.Places && [
        t("来自", "Coming from"),
        fmt((n || a).Places),
        t("个国家和地区", "countries and territories"),
      ],
      a && [
        t("IPv6 占比", "On IPv6"),
        percent(v6),
        n ? t("按网段", "of all networks") : t("按上报次数", "of all announces"),
      ],
      long && [
        t("在线峰值", "Most peers online"),
        fmt(peers(peak)),
        clock(peak[0]) + t("，最低 ", ", least ") + fmt(peers(low)),
      ],
      long && [
        t("完成下载", "Downloads completed"),
        fmt(gained(4)),
        covered && gained(4)
          ? t("平均每分钟 ", "about ") +
            rate((60 * gained(4)) / covered) +
            t(" 次", " a minute")
          : within,
      ],
      s?.Torrents && [
        t("平均每个种子", "Mean swarm"),
        decimals(s.Peers / s.Torrents, 2),
        t("个节点", "peers per torrent"),
      ],
      long && [
        t("收到上报", "Announces answered"),
        Intl.NumberFormat(en ? "en" : "zh-CN", {
          notation: "compact",
          maximumFractionDigits: 1,
        }).format(gained(5)),
        within,
      ],
    ]
      .filter(Boolean)
      .map(([title, value, note]) => {
        const tile = element("section");
        tile.append(
          element("span", title),
          element("b", value),
          element("small", note),
        );
        return tile;
      }),
  );
  $("#visitors").hidden = !a;
  if (!a) return;
  $("#basis").hidden = !a.Networks;
  const since = Math.max((n || a).Since, data.Updated - 86400);
  $("#sample").textContent =
    (n
      ? t("约 ", "About ") + fmt(whole) + t(" 个网段，每个只算一次", " networks, each counted once")
      : t("抽样 ", "Sample of ") + fmt(whole) + t(" 次上报，每 8 次取 1 次", " announces, one in 8")) +
    t("，最近 ", ", last ") +
    duration(Math.max(60, data.Updated - since));
  $("#naming").textContent = n
    ? t(
        "按客户端自报的名称，占全部网段的比例。一个网段可有多种客户端",
        "As they name themselves, share of all networks. One can have several",
      )
    : t(
        "按客户端自报的名称，占全部上报的比例",
        "As they name themselves, share of all announces",
      );
  $("#places").hidden = !(n || a).Countries;
  $("#credit").hidden = !a.DBIP;
  ranking(
    "#countries",
    ((n || a).Countries || []).map((c) => [flag(c.Name), placeName(c.Name), c.Count]),
    (n || a).Known,
  );
  ranking(
    "#clients",
    ((n || a).Clients || []).slice(0, 8).map((c) => [
      "",
      { Xunlei: t("迅雷", "Xunlei"), "Baidu Netdisk": t("百度网盘", "Baidu Netdisk") }[
        c.Name
      ] || c.Name,
      c.Count,
    ]),
    whole,
  );
  $("#v6").setAttribute("width", v6 + "%");
  $("#v6share").textContent = percent(v6);
  $("#v4share").textContent = percent(100 - v6);
}

function build(run) {
  $("#version").hidden = !run?.Version;
  if (!run?.Version) return;
  const [, commit, changed] =
    /([0-9a-f]{7,40})(-dirty)?$/.exec(run.Commit || "") || [];
  const link = $("#version a");
  link.textContent = run.Version + (commit ? " · " + commit.slice(0, 7) : "");
  link.href = $("#repo").href + (commit ? "/commit/" + commit : "");
  link.title = changed
    ? t("基于这个提交，另有本地改动", "This commit with local changes")
    : "";
}

function capacity(l) {
  const refused = l && l.RefusedPeers + l.RefusedTorrents + l.RefusedPerIP;
  $("#capacity").textContent = l
    ? (l.Peers ? t("节点上限：", "Peer limit: ") + fmt(l.Peers) + " · " : "") +
      t("因上限未登记：", "Turned away by limits: ") +
      fmt(refused)
    : "";
}

function allowances(l) {
  $("#limits").hidden = !l;
  if (!l) return;
  const hours = Math.min(
    24,
    Math.max(1, Math.ceil((Date.now() / 1000 - l.Since) / 3600)),
  );
  $("#limitsince").textContent = t(
    `被延迟或丢弃的包数，最近 ${hours} 小时 / 开机以来。正常应为 0`,
    `Delayed or dropped, last ${hours} h / since boot. Should be 0`,
  );
  list(
    "#exceeded",
    [
      ["Packets", t("每秒包数（PPS）", "Packets per second")],
      ["In", t("入站带宽", "Inbound bandwidth")],
      ["Out", t("出站带宽", "Outbound bandwidth")],
      ["Conntrack", t("连接跟踪", "Connection tracking")],
      ["LinkLocal", t("AWS 内部服务（DNS、时间等）", "AWS's own services, as DNS")],
    ].map(([key, name]) => [
      name,
      l.Total[key] == null
        ? null
        : fmt(l.Recent[key] || 0) + " / " + fmt(l.Total[key]),
    ]),
  );
  // Limits of the tracker's own traffic. Lookups of names do not concern clients.
  $("#throttled").hidden = !["Packets", "In", "Out", "Conntrack"].some(
    (key) => l.Recent[key],
  );
  list("#free", [
    [t("当前剩余", "Left now"), l.Free == null ? "—" : fmt(l.Free)],
    [
      t("最近 24 小时，最低 / 最高", "Last 24 h, lowest / highest"),
      l.Free == null ? null : fmt(l.FreeLow) + " / " + fmt(l.FreeHigh),
    ],
  ]);
  $("#scarce").hidden =
    l.Free == null || (l.Free > 0 && l.Free >= l.FreeHigh / 5);
}

function machine(h) {
  $("#host").hidden = !h;
  if (!h) return;
  $("#machine").textContent = [
    h.CPU,
    h.Cores && h.Cores + t(" 核", h.Cores > 1 ? " cores" : " core"),
    h.Kernel && "Linux " + h.Kernel,
  ]
    .filter(Boolean)
    .join(" · ");
  meters(
    "#cores",
    (h.PerCPU || []).map((core, i) => [
      "CPU " + i,
      core.Busy,
      percent(core.Busy),
      core.Softirq,
    ]),
  );
  const u = h.Usage,
    n = h.Net,
    k = h.Counters || {},
    tracked = k.ConntrackMax ? (100 * k.ConntrackCount) / k.ConntrackMax : null;
  list("#cpu", [
    [t("软中断", "Soft interrupts"), u && percent(u.Softirq)],
    [t("被宿主机占用（steal）", "Stolen by the hypervisor"), u && percent(u.Steal)],
    [t("负载 1 / 5 / 15 分钟", "Load 1 / 5 / 15 min"), h.Load?.join(" / ")],
    [
      t("可用内存", "Memory available"),
      h.MemTotal && bytes(h.MemAvailable) + " / " + bytes(h.MemTotal),
    ],
  ]);
  list("#net", [
    [t("接收", "Received"), n ? rate(n.RxPackets) + " pps" : "—"],
    [t("发送", "Sent"), n ? rate(n.TxPackets) + " pps" : "—"],
    [t("入站带宽", "Inbound"), n ? bits(n.RxBits) : "—"],
    [t("出站带宽", "Outbound"), n ? bits(n.TxBits) : "—"],
    [
      t("连接跟踪表使用率", "Connection tracking table"),
      tracked == null ? t("未启用", "off") : percent(tracked),
    ],
    [
      t("连接跟踪，已用 / 上限", "Connections tracked, now / limit"),
      tracked == null
        ? null
        : fmt(k.ConntrackCount) + " / " + fmt(k.ConntrackMax),
    ],
  ]);
  $("#conntrack").hidden = !(tracked >= 80);
  list("#drops", [
    [t("UDP 接收缓冲区满", "UDP receive buffer full"), fmt(k.UdpRcvbufErrors)],
    [t("UDP 发送缓冲区满", "UDP send buffer full"), fmt(k.UdpSndbufErrors)],
    [t("UDP 接收错误", "UDP receive errors"), fmt(k.UdpInErrors)],
    [t("CPU 收包队列溢出", "CPU backlog overflow"), fmt(k.SoftnetDropped)],
    [
      t("连接跟踪丢包", "Dropped by connection tracking"),
      k.ConntrackDropped == null ? null : fmt(k.ConntrackDropped),
    ],
    [
      t("软中断预算用尽", "Soft interrupt budget exhausted"),
      fmt(k.SoftnetSqueezed),
    ],
  ]);
  list(
    "#sysctl",
    Object.entries(h.Sysctl || {}).map(([name, values]) => [
      name,
      values.join(" "),
    ]),
  );
}
function render() {
  translate();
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
  build(s?.Runtime);
  audience(s, s && data.Audience);
  internals(s, s && data.Rates);
  allowances(data?.Limits);
  machine(data?.Host);
  $("#blocked").textContent = s?.Runtime?.Blacklist
    ? t("已屏蔽种子：", "Torrents blocked: ") + fmt(s.Runtime.Blacklist)
    : "";
  capacity(s?.Runtime?.Limits);
  all(".dmca").forEach((el) => (el.hidden = !data?.DMCA));
  all('.links a[href^="#"]').forEach(
    (el) => (el.hidden = $(el.getAttribute("href")).hidden),
  );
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
  ctx.font = "12px system-ui";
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
  timer = setTimeout(refresh, (failed ? 15 : data.Interval) * 1000);
  render();
}
document.addEventListener("visibilitychange", refresh);
render();
refresh();

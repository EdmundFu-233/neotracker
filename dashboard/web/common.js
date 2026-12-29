"use strict";
// Shared by both pages. Each has a render() of its own.
const $ = (selector) => document.querySelector(selector);
const all = (selector) => [...document.querySelectorAll(selector)];
let en = !navigator.language.startsWith("zh");
try {
  const chosen = localStorage.getItem("language");
  if (chosen) en = chosen === "en";
} catch {}
const t = (cn, english) => (en ? english : cn);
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
  mail: "M3 5h18v14H3zM3 6l9 7 9-7",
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
function translate() {
  document.documentElement.lang = en ? "en" : "zh-CN";
  all("[data-en]").forEach(
    (el) => (el.textContent = en ? el.dataset.en : el.dataset.cn),
  );
  document.title = "neotracker · " + $("h1").textContent;
  $("#lang").textContent = en ? "中文" : "English";
}
// The button shows its answer for a moment. source is selected if copying is
// not allowed, as without https.
async function copy(button, text, source) {
  const before = [...button.childNodes];
  try {
    await navigator.clipboard.writeText(text);
    button.textContent = t("已复制", "Copied");
  } catch {
    getSelection().selectAllChildren(source);
    button.textContent = t("请手动复制", "Copy manually");
  }
  setTimeout(() => button.replaceChildren(...before), 2000);
}

// Menu, copying of examples, the mark in "On this page", and the search. Pages can be read without it.
const up = document.currentScript.dataset.up;
const $ = (s) => document.querySelector(s);

$("#menu").onclick = (e) => e.target.setAttribute("aria-expanded", document.body.classList.toggle("open"));

for (const b of document.querySelectorAll(".code button")) {
  b.onclick = async () => {
    await navigator.clipboard.writeText(b.nextElementSibling.textContent);
    b.textContent = "Copied";
    setTimeout(() => (b.textContent = "Copy"), 1500);
  };
}

const inToc = new Map([...document.querySelectorAll("aside a")].map((a) => [a.hash.slice(1), a]));
const heads = [...document.querySelectorAll("main h2, main h3")];
const mark = () => {
  const at = heads.filter((h) => h.getBoundingClientRect().top < 120).pop();
  for (const [name, a] of inToc) a.classList.toggle("here", at !== undefined && name === at.id);
};
addEventListener("scroll", mark, { passive: true });
mark();

const find = $("#find");
const found = $("#found");
let index;
const search = async () => {
  const words = find.value.toLowerCase().split(/\s+/).filter(Boolean);
  if (words.length === 0) return void (found.hidden = true);
  index ??= fetch(up + "search.json").then((r) => r.json());
  const all = await index;
  const hits = [];
  for (const [to, page, title, text] of all) {
    const t = title.toLowerCase();
    const rest = (page + " " + text).toLowerCase();
    let score = page === "Reference" ? 0 : 2;
    for (const w of words) {
      if (t === w || t === w + "()") score += 30;
      else if (t.startsWith(w)) score += 14;
      else if (t.includes(w)) score += 8;
      else if (rest.includes(w)) score += 2;
      else score = -Infinity;
    }
    if (score > 0) hits.push([score - title.length / 100, to, page, title, text]);
  }
  hits.sort((a, b) => b[0] - a[0]);
  found.replaceChildren(...hits.slice(0, 12).map(([, to, page, title, text]) => {
    const li = document.createElement("li");
    const a = document.createElement("a");
    a.href = up + to;
    const strong = document.createElement("strong");
    strong.textContent = title;
    const span = document.createElement("span");
    const at = Math.max(0, text.toLowerCase().indexOf(words[0]) - 30);
    span.textContent = page + (text ? " · " + text.slice(at, at + 90) : "");
    a.append(strong, span);
    li.append(a);
    return li;
  }));
  if (hits.length === 0) {
    const li = document.createElement("li");
    li.textContent = "Nothing found";
    found.append(li);
  }
  found.hidden = false;
};
find.oninput = search;
addEventListener("keydown", (e) => {
  if (e.key === "/" && document.activeElement !== find && !e.metaKey && !e.ctrlKey) {
    e.preventDefault();
    find.focus();
  } else if (e.key === "Escape") {
    found.hidden = true;
    find.blur();
  } else if ((e.key === "ArrowDown" || e.key === "ArrowUp") && !found.hidden) {
    const links = [...found.querySelectorAll("a")];
    const next = links.indexOf(document.activeElement) + (e.key === "ArrowDown" ? 1 : -1);
    if (links.length === 0) return;
    e.preventDefault();
    (links[next] ?? find).focus();
  } else if (e.key === "Enter" && document.activeElement === find) {
    found.querySelector("a")?.click();
  }
});
addEventListener("click", (e) => {
  if (!e.target.closest(".find")) found.hidden = true;
  if (document.body.classList.contains("open") && e.target.closest("#side a")) $("#menu").click();
});

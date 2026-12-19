const el = (id: string): HTMLElement | null => document.getElementById(id);
const escId = (id: string): string =>
  typeof CSS !== 'undefined' && typeof CSS.escape === 'function'
    ? CSS.escape(id)
    : id.replace(/([^\w-])/g, '\\$1');
const saveText = (id: string, mutate: (e: HTMLElement) => void) => {
  const e = el(id);
  if (!e) return;
  e.dataset.prev = e.textContent ?? '';
  mutate(e);
};
const num = (id: string, by: number, parse: (s: string) => number) => {
  const e = el(id);
  if (!e) return;
  const v = parse(e.textContent ?? '0');
  if (Number.isNaN(v)) return;
  e.dataset.prev = e.textContent ?? '';
  e.textContent = String(v + by);
};
const pending = (id: string, html: string, prepend: boolean) => {
  const c = el(id);
  if (!c) return;
  const t = document.createElement('template');
  t.innerHTML = html;
  const nodes: HTMLElement[] = t.content.children
    ? (Array.from(t.content.children) as HTMLElement[])
    : t.content.firstElementChild
      ? [t.content.firstElementChild as HTMLElement]
      : [];
  const list = prepend ? nodes.reverse() : nodes;
  for (const n of list) {
    n.dataset.optimisticPending = '1';
    prepend ? c.prepend(n) : c.appendChild(n);
  }
};

(window as any).revet = { opt: {
  incrInt:       (id: string, by: number) => num(id,  by, s => parseInt(s, 10)),
  decrInt:       (id: string, by: number) => num(id, -by, s => parseInt(s, 10)),
  incrFloat:     (id: string, by: number) => num(id,  by, parseFloat),
  decrFloat:     (id: string, by: number) => num(id, -by, parseFloat),
  setText:       (id: string, val: string) => saveText(id, e => { e.textContent = val; }),
  restoreText:   (id: string) => { const e = el(id); if (e && e.dataset.prev !== undefined) e.textContent = e.dataset.prev; },
  toggleClass:   (id: string, cls: string) => { const e = el(id); if (!e) return; e.dataset.prevClass = e.classList.contains(cls) ? '1' : '0'; e.classList.toggle(cls); },
  rollbackClass: (id: string, cls: string) => { const e = el(id); if (!e) return; e.dataset.prevClass === '1' ? e.classList.add(cls) : e.classList.remove(cls); },
  addClass:      (id: string, cls: string) => el(id)?.classList.add(cls),
  removeClass:   (id: string, cls: string) => el(id)?.classList.remove(cls),
  appendPending:  (id: string, html: string) => pending(id, html, false),
  prependPending: (id: string, html: string) => pending(id, html, true),
  removePending:  (id: string) => { if (!id) return; document.querySelectorAll(`#${escId(id)}>[data-optimistic-pending]`).forEach(e => (e as HTMLElement).remove()); },
}};

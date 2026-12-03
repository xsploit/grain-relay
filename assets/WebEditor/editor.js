"use strict";

const bridge = window.chrome?.webview;
const byId = id => document.getElementById(id);
const send = command => bridge?.postMessage(command);
const values = new Map();
const bindings = new Map();
const painters = [];
const expanded = new Set();
const insertMime = "application/x-grain-relay-insert";
let config;
let groups;
let reference = false;
let ready = false;
let busy = false;
let page = "synth";
let selectedEnv = "envA";
let selectedModule = -1;
let activeOnly = false;
let dragInsert;
let activeGesture;
let fxCards = [];
let routeTable;
let previews = {};
let ottMeters = null;
let meterPolling = false;
let editRevision;
let catalogRevision = 0;

function node(tag, className, text) {
  const result = document.createElement(tag);
  if (className) result.className = className;
  if (text !== undefined) result.textContent = text;
  return result;
}

function button(text, action, className, label) {
  const result = node("button", className, text);
  result.type = "button";
  if (label) result.setAttribute("aria-label", label);
  result.addEventListener("click", action);
  return result;
}

const param = id => config.params[id];
const read = id => values.get(id)?.[0] ?? param(id)?.defaultValue ?? 0;
const label = id => param(id)?.label ?? "—";
const clamp = value => Math.min(1, Math.max(0, value));
const stringChoice = item => typeof item === "object" ? item.label : item;
const groupParams = key => groups.get(key)?.params ?? [];
const groupTitle = key => groups.get(key)?.name ?? "";
const contextParams = key => groupParams(key).filter(visibleParam);
const findLabel = (ids, expression) => ids.find(id => expression.test(label(id)));
const isReferenceSwitch = id => reference && config.context?.referenceSwitches?.includes(id);
const rateMacroActive = () => reference && read(config.context?.rateMacroEnabled) >= .5;

function visibleParam(id) {
  const {rateMacro, rateB} = config.context ?? {};
  if (id !== undefined && id === rateB && rateMacroActive()) return false;
  if (id !== undefined && id === rateMacro && !rateMacroActive()) return false;
  return param(id) && !(reference
    ? config.context?.originalOnly?.includes(id)
    : config.context?.refOnly?.includes(id));
}

function format(id) {
  const meta = param(id);
  return values.get(id)?.[1]
    ?? (meta && stringChoice(contextChoices(id)[Math.round(read(id) * meta.steps)]))
    ?? (Math.round(100 * (meta?.bipolar ? 2 * read(id) - 1 : read(id))) + "%");
}

function normalize(id, value) {
  const steps = isReferenceSwitch(id) ? 1 : (param(id)?.steps || 0);
  const bounded = clamp(value);
  return steps ? Math.round(bounded * steps) / steps : bounded;
}

function observe(id, element, paint) {
  if (!bindings.has(id)) bindings.set(id, []);
  bindings.get(id).push({element, paint});
  paint();
}

function paintParam(id) {
  const live = (bindings.get(id) ?? []).filter(binding => binding.element.isConnected);
  if (live.length) bindings.set(id, live);
  else bindings.delete(id);
  for (const {paint} of live) paint();
}

function prune() {
  for (const [id, group] of bindings) {
    const live = group.filter(binding => binding.element.isConnected);
    if (live.length) bindings.set(id, live);
    else bindings.delete(id);
  }
  for (let i = painters.length - 1; i >= 0; --i) {
    if (!painters[i].element.isConnected) {
      resize.unobserve(painters[i].element);
      painters.splice(i, 1);
    }
  }
}

function drawPreviews() {
  for (const {element, paint} of painters) {
    if (element.getClientRects().length) paint();
  }
}

function optimistic(id, value) {
  values.set(id, [value, undefined]);
  paintParam(id);
  drawPreviews();
}

function setParam(id, next) {
  if (!ready || busy || param(id)?.readOnly) return;
  send("set " + id + " " + normalize(id, next));
}

function stopGesture() {
  if (!activeGesture) return;
  const {id, next, last, momentary, clear} = activeGesture;
  if (momentary) send("update " + id + " 0");
  else if (next !== last) send("update " + id + " " + next);
  send("end " + id);
  activeGesture = null;
  clear();
}

function forgetGesture() {
  if (!activeGesture) return;
  activeGesture.clear();
  activeGesture = null;
}

function useKnob(id, knob) {
  const vertical = knob.getAttribute("aria-orientation") === "vertical";
  let pointer;
  knob.addEventListener("pointerdown", event => {
    if (event.button !== 0 || busy || !ready) return;
    stopGesture();
    pointer = {id: event.pointerId, x: event.clientX, y: event.clientY, start: read(id)};
    knob.focus();
    knob.setPointerCapture(event.pointerId);
  });
  knob.addEventListener("pointermove", event => {
    if (pointer?.id !== event.pointerId || busy) return;
    const distance = (pointer.y - event.clientY) + (vertical ? 0 : (event.clientX - pointer.x) * .35);
    const sensitivity = event.shiftKey ? 800 : 150;
    if (!activeGesture) {
      if (Math.abs(distance) < 2) return;
      activeGesture = {id, next: pointer.start, last: pointer.start, lastTime: 0, clear: () => { pointer = null; }};
      send("begin " + id);
    }
    if (activeGesture.id !== id) return;
    const next = normalize(id, pointer.start + distance / sensitivity);
    if (next === activeGesture.next) return;
    activeGesture.next = next;
    optimistic(id, next);
    const now = performance.now();
    if (now - activeGesture.lastTime >= 24) {
      activeGesture.last = next;
      activeGesture.lastTime = now;
      send("update " + id + " " + next);
    }
  });
  function end(event) {
    if (pointer?.id !== event.pointerId) return;
    if (activeGesture?.id === id) stopGesture();
    pointer = null;
  }
  for (const name of ["pointerup", "pointercancel", "lostpointercapture"]) knob.addEventListener(name, end);
  knob.addEventListener("dblclick", () => setParam(id, param(id).defaultValue));
  knob.addEventListener("keydown", event => {
    const step = param(id).steps ? 1 / param(id).steps : (event.shiftKey ? .002 : .02);
    const edits = {ArrowUp: read(id) + step, ArrowRight: read(id) + step, ArrowDown: read(id) - step,
      ArrowLeft: read(id) - step, Home: param(id).defaultValue};
    if (!(event.key in edits)) return;
    event.preventDefault();
    setParam(id, edits[event.key]);
  });
}

function selectControl(id) {
  const select = node("select");
  const choices = contextChoices(id);
  select.setAttribute("aria-label", label(id));
  choices.forEach((item, index) => select.append(new Option(stringChoice(item), String(index))));
  select.addEventListener("change", () => setParam(id, Number(select.value) / param(id).steps));
  observe(id, select, () => {
    select.value = String(Math.round(param(id).steps * read(id)));
    select.title = format(id);
  });
  return select;
}

function makeControl(id, caption = label(id), kind) {
  const meta = param(id);
  const control = node("div", "control");
  control.dataset.param = id;
  control.dataset.label = label(id);
  control.title = label(id);
  const captionNode = node("span", "control-name", caption);
  const result = node("span", "value");
  const isSwitch = isReferenceSwitch(id) || (meta.steps === 1 && meta.choices?.length === 2 && meta.choices.every((c, i) =>
    new RegExp(i === 0 ? "^(Off|Disabled)$" : "^(On|Enabled)$", "i").test(stringChoice(c))));
  if (meta.readOnly) {
    control.dataset.kind = "label";
    control.append(captionNode, result);
    observe(id, result, () => { result.textContent = format(id); });
  } else if (meta.momentary) {
    control.dataset.kind = "toggle";
    const press = button("Trigger", () => {}, "switch", label(id));
    const down = () => {
      if (activeGesture?.id === id || busy || !ready) return;
      stopGesture();
      activeGesture = {id, next: 1, momentary: true, clear: () => press.setAttribute("aria-pressed", "false")};
      press.setAttribute("aria-pressed", "true");
      send("begin " + id);
      send("update " + id + " 1");
    };
    const up = () => { if (activeGesture?.id === id) stopGesture(); };
    press.setAttribute("aria-pressed", "false");
    press.addEventListener("pointerdown", event => {
      if (event.button !== 0) return;
      press.setPointerCapture(event.pointerId);
      down();
    });
    for (const name of ["pointerup", "pointercancel", "lostpointercapture", "blur"]) press.addEventListener(name, up);
    press.addEventListener("keydown", event => {
      if (event.key === " " || event.key === "Enter") { event.preventDefault(); down(); }
    });
    press.addEventListener("keyup", event => {
      if (event.key === " " || event.key === "Enter") { event.preventDefault(); up(); }
    });
    control.append(captionNode, press);
  } else if (isSwitch) {
    control.dataset.kind = "toggle";
    const toggle = button("", () => setParam(id, read(id) >= .5 ? 0 : 1), "switch", label(id));
    control.append(captionNode, toggle);
    observe(id, toggle, () => {
      const on = read(id) >= .5;
      toggle.textContent = on ? "On" : "Off";
      toggle.setAttribute("aria-pressed", String(on));
    });
  } else if (meta.choices?.length && !meta.numeric && kind !== "rotary") {
    control.dataset.kind = "select";
    control.append(captionNode, selectControl(id));
  } else {
    control.dataset.kind = meta.steps ? "step" : "knob";
    const knob = node("div", kind === "fader" ? "scream-fader" : "knob-face");
    knob.tabIndex = 0;
    knob.setAttribute("role", "slider");
    if (kind === "fader") knob.setAttribute("aria-orientation", "vertical");
    knob.setAttribute("aria-label", label(id));
    knob.setAttribute("aria-valuemin", "0");
    knob.setAttribute("aria-valuemax", "1");
    observe(id, knob, () => {
      const value = read(id);
      knob.style.setProperty("--position", value);
      const center = meta.bipolar ? .5 : 0;
      knob.style.setProperty("--arc-start", Math.min(value, center) * 270 + "deg");
      knob.style.setProperty("--arc-end", Math.max(value, center) * 270 + "deg");
      knob.style.setProperty("--pointer", (-135 + value * 270) + "deg");
      knob.setAttribute("aria-valuenow", String(value));
      knob.setAttribute("aria-valuetext", format(id));
      result.textContent = format(id);
    });
    useKnob(id, knob);
    control.append(result, knob, captionNode);
  }
  return control;
}

function panel(key, title, accent = "cyan", css = "synth-panel") {
  const card = node("article", css);
  card.dataset.group = key;
  card.dataset.accent = accent;
  const head = node("header", "panel-header");
  head.append(node("h2", "", title));
  card.append(head);
  return card;
}

function controls(ids, columns, css) {
  const grid = node("div", "card-grid" + (css ? " " + css : ""));
  if (columns) grid.style.setProperty("--columns", String(columns));
  for (const id of ids) {
    if (visibleParam(id)) grid.append(makeControl(id));
  }
  return grid;
}

const resize = new ResizeObserver(drawPreviews);

function canvasGraph(card, aria, preview, info, marker = null, unipolar = false) {
  const graph = node("div", "graph");
  const canvas = node("canvas");
  canvas.setAttribute("role", "img");
  canvas.setAttribute("aria-label", aria);
  const plot = node("div", "graph-plot");
  plot.append(canvas);
  const caption = node("div", "graph-caption");
  const left = node("span");
  const right = node("span");
  caption.append(left, right);
  graph.append(plot, caption);
  card.append(graph);
  const paint = () => {
    const bounds = canvas.getBoundingClientRect();
    if (!bounds.width || !bounds.height) return;
    const scale = Math.min(2, window.devicePixelRatio || 1);
    const w = bounds.width;
    const h = bounds.height;
    const width = Math.round(w * scale);
    const height = Math.round(h * scale);
    if (canvas.width !== width || canvas.height !== height) {
      canvas.width = width;
      canvas.height = height;
    }
    const ctx = canvas.getContext("2d");
    ctx.setTransform(scale, 0, 0, scale, 0, 0);
    ctx.clearRect(0, 0, w, h);
    const color = getComputedStyle(card).getPropertyValue("--accent").trim();
    ctx.strokeStyle = "#293744";
    ctx.lineWidth = 1;
    ctx.beginPath();
    for (let column = 1; column < 8; ++column) {
      const x = Math.round(column * w / 8) + .5;
      ctx.moveTo(x, 0); ctx.lineTo(x, h);
    }
    for (let row = 1; row < 4; ++row) {
      const y = Math.round(row * h / 4) + .5;
      ctx.moveTo(0, y); ctx.lineTo(w, y);
    }
    ctx.stroke();
    const points = preview();
    canvas.dataset.points = String(points?.length ?? 0);
    if (points?.length > 1) {
      const padding = 6;
      const x = i => padding + i / (points.length - 1) * (w - 2 * padding);
      const y = value => unipolar
        ? h - padding - clamp(value) * (h - 2 * padding)
        : h / 2 - Math.max(-1, Math.min(1, value)) * (h / 2 - padding);
      ctx.beginPath();
      points.forEach((value, i) => i ? ctx.lineTo(x(i), y(value)) : ctx.moveTo(x(i), y(value)));
      ctx.strokeStyle = color;
      ctx.lineWidth = 1.7;
      ctx.stroke();
      ctx.lineTo(w - padding, h - padding);
      ctx.lineTo(padding, h - padding);
      ctx.closePath();
      ctx.fillStyle = color + "19";
      ctx.fill();
    } else if (marker) {
      const x = 7 + marker() * (w - 14);
      ctx.fillStyle = color;
      ctx.fillRect(x - 1, h * .17, 2, h * .66);
      ctx.fillRect(x - 4, h * .5 - 3, 8, 6);
    }
    const [title, value] = info(Boolean(points?.length));
    left.textContent = title;
    right.textContent = value;
    caption.hidden = !title && !value;
  };
  painters.push({element: canvas, paint});
  resize.observe(canvas);
}

function makeOscillator(side) {
  const key = "osc" + side;
  const ids = contextParams(key);
  const wave = findLabel(ids, /^(Wave|Reference) [AB]$/);
  const index = findLabel(ids, /^Index [AB]$/);
  const motion = findLabel(ids, /^Motion [AB]$/);
  const shift = findLabel(ids, /^Shift [AB]$/);
  const level = findLabel(ids, /^Level [AB]$/);
  const power = findLabel(ids, /^Osc [AB] Enabled$/);
  const card = panel(key, "Graintable " + side, side === "A" ? "cyan" : "amber", "synth-panel oscillator");
  if (power !== undefined) card.firstChild.append(makeControl(power, "On"));
  const tuning = controls(ids.filter(id => ![wave, index, motion, shift, level, power].includes(id)), 3);
  if (wave !== undefined) {
    const selector = makeControl(wave, "Graintable");
    selector.classList.add("wide");
    tuning.prepend(selector);
  }
  card.append(tuning);
  canvasGraph(card, "Graintable " + side + " preview", () => previews[key],
    hasWave => [hasWave ? "GRAIN PREVIEW" : "GRAIN POSITION", index === undefined ? "" : format(index)],
    () => index === undefined ? 0 : read(index));
  card.append(controls([index, motion, shift, level], 4, "knobs"));
  return card;
}

function makeField(key, title, accent, css) {
  const card = panel(key, title, accent, "synth-panel " + (css || ""));
  if (css === "filter") {
    canvasGraph(card, title + " response", () => previews[key], available => [available ? "RESPONSE" : "", ""]);
  }
  const grid = controls(contextParams(key));
  const shortLabels = css === "filter" ? {
    [title]: "Mode",
    ["Cutoff " + title.at(-1)]: "Cutoff",
    ["Resonance " + title.at(-1)]: "Res",
    ["Filter Env " + title.at(-1)]: "Env",
    ["Key Track " + title.at(-1)]: "Track",
  } : css === "shaper" ? {
    "A Into Filter B": "A → Filt B",
    "B Into Filter B": "B → Filt B",
    "A Into Shaper": "A → Shape",
    "B Into Shaper": "B → Shape",
  } : {};
  for (const control of grid.children) {
    if (Object.hasOwn(shortLabels, control.dataset.label)) {
      control.querySelector(".control-name").textContent = shortLabels[control.dataset.label];
    }
  }
  card.append(grid);
  return card;
}

function renderSynth() {
  const voice = node("div", "voice-rail");
  const sub = makeField("sub", "Clean sub", "mint");
  const subWave = Array.from({length: 96}, (_, i) => .75 * Math.sin(i / 95 * Math.PI * 4));
  canvasGraph(sub, "Sine sub waveform", () => subWave, () => ["POST FX", "SINE"]);
  const subGraph = sub.querySelector(".graph");
  subGraph.classList.add("sub-graph");
  voice.append(sub, makeField("voice", "Voicing / output", "mint"));

  const filters = node("div", "filter-rail");
  filters.append(makeField("filterA", "Filter A", "cyan", "filter"),
    makeField("filterB", "Filter B", "amber", "filter"),
    makeField("shaper", "Shaper / routing", "mint", "shaper"));
  byId("synth-page").replaceChildren(voice, makeOscillator("A"), makeOscillator("B"), filters);
}

function envelopePoints(key) {
  const ids = groupParams(key);
  const attack = findLabel(ids, /attack/i);
  const decay = findLabel(ids, /decay/i);
  const sustain = findLabel(ids, /sustain/i);
  const release = findLabel(ids, /release/i);
  if ([attack, decay, sustain, release].some(id => id === undefined)) return [];
  const length = id => 5 + Math.round(20 * read(id));
  const segment = (from, to, count) => Array.from({length: count}, (_, i) => from + (to - from) * i / (count - 1));
  const held = read(sustain);
  return [...segment(0, 1, length(attack)), ...segment(1, held, length(decay)),
    ...segment(held, held, 16), ...segment(held, 0, length(release))];
}

function renderDeck() {
  const env = panel(selectedEnv, "Envelope", selectedEnv === "envB" ? "amber" : "cyan", "deck-panel");
  const envTabs = node("div", "deck-tabs");
  envTabs.setAttribute("role", "tablist");
  envTabs.setAttribute("aria-label", "Envelopes");
  for (const [key, name] of [["envA", "AMP A"], ["envB", "AMP B"], ["envF", "FILTER"]]) {
    const tab = button(name, () => {
      if (selectedEnv === key) return;
      stopGesture();
      selectedEnv = key;
      renderDeck();
      prune();
      byId("env-" + key).focus();
      drawPreviews();
    });
    tab.id = "env-" + key;
    tab.setAttribute("role", "tab");
    tab.setAttribute("aria-selected", String(selectedEnv === key));
    envTabs.append(tab);
  }
  env.firstChild.replaceWith(envTabs);
  canvasGraph(env, "ADSR envelope preview", () => previews[selectedEnv] ?? envelopePoints(selectedEnv),
    () => ["ENVELOPE", "ADSR"], null, true);
  env.append(controls(contextParams(selectedEnv)));

  const modulators = ["A", "B"].map(side => {
    const key = "mod" + side;
    const ids = contextParams(key);
    const card = panel(key, "Modulator " + side, side === "A" ? "cyan" : "amber", "deck-panel");
    const shape = findLabel(ids, /^Curve [AB]$/);
    const rate = side === "B" && rateMacroActive()
      ? config.context?.rateMacro : findLabel(ids, /^Rate [AB]$/);
    const sync = findLabel(ids, /^Sync [AB]$/);
    const oneShot = findLabel(ids, /^One Shot [AB]$/);
    const on = findLabel(ids, /^Mod [AB] Enabled$/);
    const top = card.firstChild;
    top.append(button("Details", () => showPage("modulation", key), "deck-action", "Details for Modulator " + side));
    canvasGraph(card, "Modulator " + side + " curve", () => previews[key],
      available => [available ? "CURVE" : "CURVE PREVIEW UNAVAILABLE", shape === undefined ? "" : format(shape)]);
    const grid = node("div", "card-grid modulator-glance");
    for (const [id, caption] of [[shape,"Curve"], [rate,"Rate"], [sync,"Sync"], [oneShot,"One shot"], [on,"Enabled"]]) {
      if (visibleParam(id)) grid.append(makeControl(id, caption));
    }
    card.append(grid);
    return card;
  });

  const macros = panel("rotaries", "Rack macros", "mint", "deck-panel deck-macros");
  macros.firstChild.append(button("Routes", () => showPage("modulation", "routes"), "deck-action", "Show imported rack routes"));
  const ids = contextParams("rotaries").filter(id => /^Rack Rotary [1-4]$/.test(label(id)));
  const grid = node("div", "card-grid");
  ids.forEach((id, i) => grid.append(makeControl(id, "Rotary " + (i + 1))));
  macros.append(grid);
  byId("mod-deck").replaceChildren(env, ...modulators, macros);
}

function renderInstrument() {
  renderSynth();
  renderDeck();
  renderModulation();
  prune();
  drawPreviews();
}

function contextChoices(id) {
  const meta = param(id);
  return (reference && meta.referenceChoices) || meta.choices || [];
}

function decodeRoutes() {
  const data = config.routeEncoding;
  const ids = groupParams("routes");
  if (!data || !ids.length) return [];
  const kinds = ["Unit", "Signed", "Choice", "Switch", "Power", "Fixed"];
  const rows = [];
  for (let i = 0; i + 2 < ids.length; i += 3) {
    const selector = Math.round(read(ids[i]) * data.selectorScale);
    if (!selector) break;
    const targetId = (selector & data.targetMask) - 1;
    const sourceId = data.sources[(selector >> 10) & 7];
    if (targetId < 0 || sourceId === undefined || !param(targetId)) continue;
    const from = Math.round(read(ids[i + 1]) * data.rangeScale) - data.rangeBias;
    const to = Math.round(read(ids[i + 2]) * data.rangeScale) - data.rangeBias;
    const kind = (selector >> 13) & 7;
    rows.push({source: label(sourceId), target: label(targetId), from, to, kind: kinds[kind] ?? "Unknown"});
  }
  return rows;
}

function paintRoutes() {
  if (!routeTable) return;
  const {table, tbody, empty} = routeTable;
  const rows = decodeRoutes();
  table.hidden = !rows.length;
  empty.hidden = Boolean(rows.length);
  tbody.replaceChildren(...rows.map(row => {
    const tr = node("tr");
    for (const cell of [row.source, row.target, row.from, row.to, row.kind]) tr.append(node("td", "", String(cell)));
    return tr;
  }));
}

function renderModulation() {
  const grid = node("div", "modulation-grid");
  for (const key of ["modA", "modB", "velocity", "wheel", "rotaries", "other"]) {
    const ids = contextParams(key);
    if (!ids.length) continue;
    const card = panel(key, groupTitle(key), key === "modB" ? "amber" : key === "rotaries" ? "mint" : "cyan", "routing-card");
    card.append(controls(ids));
    grid.append(card);
  }
  const routes = panel("routes", "Imported rack routes", "mint", "routing-card routes-card");
  const table = node("table", "route-table");
  const head = node("thead");
  const headers = node("tr");
  for (const title of ["Source", "Destination", "Native min", "Native max", "Scale"]) headers.append(node("th", "", title));
  head.append(headers);
  const tbody = node("tbody");
  table.append(head, tbody);
  const empty = node("p", "empty-message", "This preset has no imported rack routes.");
  routes.append(table, empty);
  grid.append(routes);
  routeTable = {table, tbody, empty};
  paintRoutes();
  byId("modulation-page").replaceChildren(grid);
}

const effectIsOn = effect => Math.abs(read(effect.power) - effect.on) < 1e-5;

function sortModules() {
  return config.modules.map((_, i) => i).sort((a, b) => {
    const first = config.modules[a].order;
    const second = config.modules[b].order;
    if (first === null || second === null) return Number(first === null) - Number(second === null) || a - b;
    return read(first) - read(second) || first - second;
  });
}

function selectModule(index, scroll = false) {
  selectedModule = index;
  for (const [i, {card, nav}] of fxCards.entries()) {
    card.dataset.selected = nav.dataset.selected = String(index === i);
  }
  if (scroll) fxCards[index].card.scrollIntoView({block: "nearest"});
}

function moveModule(from, to) {
  if (busy || from === to || config.modules[from]?.order == null || config.modules[to]?.order == null) return;
  send("move " + from + " " + to);
}

function mountEffectGrip(index, card, head, top) {
  const effect = config.modules[index];
  if (effect.order == null) {
    top.append(node("span", "effect-fixed-tag", "Post"));
    return;
  }
  const grip = button("⠿", () => {}, "effect-grip", "Reorder " + effect.name);
  grip.draggable = true;
  grip.title = "Drag to reorder or use Up and Down.";
  top.append(grip);
  grip.addEventListener("keydown", event => {
    if (!["ArrowUp", "ArrowDown"].includes(event.key)) return;
    event.preventDefault();
    const chain = sortModules().filter(i => !fxCards[i].card.hidden && config.modules[i].order !== null);
    const pos = chain.indexOf(index);
    const neighbor = chain[pos + (event.key === "ArrowUp" ? -1 : 1)];
    if (neighbor !== undefined) moveModule(index, neighbor);
  });
  grip.addEventListener("dragstart", event => {
    if (busy) { event.preventDefault(); return; }
    dragInsert = index;
    event.dataTransfer.setData(insertMime, String(index));
    event.dataTransfer.effectAllowed = "move";
  });
  grip.addEventListener("dragend", () => {
    dragInsert = undefined;
    for (const {card: item} of fxCards) delete item.dataset.drop;
  });
  card.addEventListener("dragover", event => {
    if (dragInsert === undefined || dragInsert === index) return;
    event.preventDefault();
    event.dataTransfer.dropEffect = "move";
    const order = sortModules();
    card.dataset.drop = order.indexOf(dragInsert) > order.indexOf(index) ? "above" : "below";
  });
  card.addEventListener("dragleave", event => {
    if (!card.contains(event.relatedTarget)) delete card.dataset.drop;
  });
  card.addEventListener("drop", event => {
    if (dragInsert === undefined) return;
    event.preventDefault();
    moveModule(dragInsert, index);
    delete card.dataset.drop;
  });
}

function buildOttBands(body, ids) {
  const bands = node("div", "ott-bands");
  for (const [i, name] of ["Low", "Mid", "High"].entries()) {
    const bandIds = ids.filter(id => label(id).startsWith("OTT " + name + " "));
    if (!bandIds.length) continue;
    const band = node("section", "ott-band");
    band.append(node("h3", "", name));
    const grid = node("div", "ott-band-controls");
    bandIds.forEach(id => grid.append(makeControl(id, label(id).slice(5 + name.length))));
    const meter = node("div", "ott-meter");
    meter.hidden = true;
    meter.dataset.band = i;
    meter.setAttribute("role", "meter");
    meter.setAttribute("aria-valuemin", "-36");
    meter.setAttribute("aria-valuemax", "36");
    meter.setAttribute("aria-label", "OTT " + name + " gain");
    meter.append(node("span", "ott-meter-fill"));
    band.append(meter, grid);
    bands.append(band);
  }
  body.append(bands);
}

function showScreamControls(body, ids) {
  const controls = new Map(ids.map(id => [label(id), id]));
  const sections = [
    ["Damage", [["Damage On", "On"], ["Damage Type", "Type", "rotary"], ["Damage", "Damage Control"],
      ["Damage P1", "P1"], ["Damage P2", "P2"]]],
    ["Cut", [["Cut On", "On"], ["Cut Low", "Low", "fader"], ["Cut Mid", "Mid", "fader"], ["Cut High", "High", "fader"]]],
    ["Body", [["Body On", "On"], ["Body Resonance", "Resonance"], ["Body Scale", "Scale"],
      ["Body Auto", "Auto"], ["Body Type", "Type", "rotary"]]],
    ["Output", [["Scream Master", "Master"]]]
  ];
  const modeKnobs = [
    ["Tone", "Presence"], ["Tone", "Presence"], ["Tone", "Presence"], ["Contour", "Bias"],
    ["Speed", "Compression"], ["Size", "Frequency"], ["Ring", "Frequency"], ["Sharpness", "Bias"],
    ["Resolution", "Rate"], ["Tone", "Frequency"]
  ];
  const panel = node("div", "scream-panel");
  const damageType = controls.get("Damage Type");
  for (const [name, fields] of sections) {
    const section = node("fieldset", "scream-section");
    section.dataset.section = name;
    section.append(node("legend", "", name));
    const row = node("div", "scream-controls");
    for (const [key, caption, kind] of fields) {
      const id = controls.get(key);
      const item = makeControl(id, caption, kind);
      if (key === "Damage P1" || key === "Damage P2") {
        const knob = key.endsWith("1") ? 0 : 1;
        const title = item.querySelector(".control-name");
        const dial = item.querySelector("[role=slider]");
        observe(damageType, item, () => {
          const mode = Math.round(read(damageType) * (modeKnobs.length - 1));
          const functionName = modeKnobs[mode][knob];
          title.textContent = functionName;
          dial.setAttribute("aria-label", key + ": " + functionName);
          item.title = key + ": " + functionName;
        });
      }
      row.append(item);
    }
    section.append(row);
    panel.append(section);
  }
  body.append(panel);
}

function fillEffectBody(effect, index, body) {
  if (effect.name === "Scream 4") {
    body.replaceChildren();
    showScreamControls(body, effect.params);
    return;
  }
  const grid = node("div", "effect-controls");
  const all = effect.params.filter(id => param(id));
  const ott = effect.name === "OTT";
  const regular = ott ? all.filter(id => !/^OTT (Low|Mid|High) /.test(label(id))) : all;
  const visible = expanded.has(index) ? regular : regular.slice(0, 8);
  visible.forEach(id => grid.append(makeControl(id)));
  if (!visible.length) grid.append(node("p", "", "No additional controls"));
  body.replaceChildren(grid);
  if (ott) buildOttBands(body, all);
}

function makeEffect(effect, index) {
  const card = node("article", "effect");
  card.dataset.name = effect.name;
  card.dataset.index = index;
  const head = node("header", "effect-header");
  const top = node("div", "effect-head-top");
  const body = node("div", "effect-body");
  mountEffectGrip(index, card, head, top);

  const switchPower = () => setParam(effect.power, effectIsOn(effect) ? 0 : effect.on);
  const meta = param(effect.power);
  const powerControl = meta.steps > 1
    ? selectControl(effect.power) : button("", switchPower, "effect-power", "Toggle " + effect.name);
  powerControl.classList.add("effect-power");
  top.append(powerControl);
  head.append(top, node("h3", "effect-title", effect.name));
  const nav = node("div", "nav-item");
  const led = button("", switchPower, "nav-led", "Toggle " + effect.name);
  const name = button(effect.name, () => selectModule(index, true), "nav-name", "Show " + effect.name);
  name.title = effect.name;
  nav.append(led, name);
  const paint = () => {
    const active = effectIsOn(effect);
    for (const item of [nav, led, card, powerControl]) item.dataset.on = String(active);
    led.setAttribute("aria-pressed", String(active));
    if (powerControl.tagName === "BUTTON") {
      powerControl.setAttribute("aria-pressed", String(active));
      powerControl.textContent = active ? "On" : "Bypass";
    }
  };
  observe(effect.power, card, paint);

  if (effect.name !== "Scream 4" &&
      effect.params.filter(id => effect.name !== "OTT" || !/^OTT (Low|Mid|High) /.test(label(id))).length > 8) {
    const more = button("All controls", () => {
      const open = !expanded.has(index);
      if (open) expanded.add(index);
      else expanded.delete(index);
      more.textContent = open ? "Fewer controls" : "All controls";
      more.setAttribute("aria-expanded", String(open));
      fillEffectBody(effect, index, body);
      prune();
      paintOttMeters();
    }, "effect-more");
    more.setAttribute("aria-expanded", "false");
    head.append(more);
  }
  fillEffectBody(effect, index, body);
  card.append(head, body);
  return {card, nav};
}

function paintOttMeters() {
  if (!Array.isArray(ottMeters) || page !== "effects") return;
  for (const meter of byId("chain").querySelectorAll(".ott-meter")) {
    const [level, gain] = ottMeters[Number(meter.dataset.band)] ?? [];
    if (!Number.isFinite(gain) || !Number.isFinite(level)) continue;
    const dB = value => 20 * Math.log10(Math.max(value, .0001));
    const gainDb = Math.max(-36, Math.min(36, dB(gain)));
    meter.hidden = false;
    meter.setAttribute("aria-valuenow", String(gainDb));
    meter.setAttribute("aria-valuetext", gainDb.toFixed(1) + " dB gain");
    meter.title = gainDb.toFixed(1) + " dB gain, " + dB(level).toFixed(1) + " dBFS level";
    meter.style.setProperty("--left", (50 + Math.min(0, gainDb) / .72) + "%");
    meter.style.setProperty("--width", Math.abs(gainDb) / .72 + "%");
    meter.dataset.down = String(gainDb < 0);
  }
}

const ottObserver = new IntersectionObserver(entries => {
  const entry = entries[entries.length - 1];
  if (entry) syncMeterPolling(entry.isIntersecting);
}, {root: byId("chain")});

function syncMeterPolling(visible) {
  const ott = config?.modules.find(effect => effect.name === "OTT");
  const shouldPoll = page === "effects" && Boolean(visible && ott && effectIsOn(ott));
  if (shouldPoll === meterPolling) return;
  meterPolling = shouldPoll;
  send("meters " + Number(meterPolling));
}

function updateMeterVisibility() {
  const ott = byId("chain").querySelector('.effect[data-name="OTT"]');
  if (page !== "effects" || !ott || ott.hidden) { syncMeterPolling(false); return; }
  const bounds = byId("chain").getBoundingClientRect();
  const module = ott.getBoundingClientRect();
  syncMeterPolling(module.top < bounds.bottom && module.bottom > bounds.top);
}

function updateFxOrder() {
  if (!fxCards.length) return;
  const order = sortModules();
  const chain = byId("chain");
  const nav = byId("nav-list");
  for (const [position, i] of order.entries()) {
    const {card, nav: item} = fxCards[i];
    if (chain.children[position] !== card) chain.insertBefore(card, chain.children[position] ?? null);
    if (nav.children[position] !== item) nav.insertBefore(item, nav.children[position] ?? null);
  }
}

function updateFxVisibility() {
  let active = 0;
  for (const [i, {card, nav}] of fxCards.entries()) {
    const on = effectIsOn(config.modules[i]);
    if (on) active++;
    card.hidden = nav.hidden = (activeOnly && !on);
  }
  byId("chain-count").textContent = active + " active";
  updateMeterVisibility();
}

function renderFx() {
  fxCards = config.modules.map(makeEffect);
  updateFxOrder();
  updateFxVisibility();
  selectModule(selectedModule);
  const ott = byId("chain").querySelector('.effect[data-name="OTT"]');
  if (ott) ottObserver.observe(ott);
}

function showPage(next, group) {
  stopGesture();
  const firstFx = next === "effects" && !fxCards.length;
  page = next;
  byId("synth-page").hidden = next !== "synth";
  byId("rack-page").hidden = next !== "effects";
  byId("modulation-page").hidden = next !== "modulation";
  for (const name of ["synth", "effects", "modulation"]) {
    byId("page-" + name).setAttribute("aria-pressed", String(name === next));
  }
  if (firstFx) renderFx();
  if (next === "modulation" && group) byId("modulation-page").querySelector('[data-group="' + group + '"]')?.scrollIntoView({block: "nearest"});
  drawPreviews();
  updateMeterVisibility();
  paintOttMeters();
}

function configurePresets() {
  const select = byId("preset-select");
  const bankGroups = new Map();
  select.replaceChildren(new Option("Working Patch", ""));
  config.presets.forEach(({name, group}, index) => {
    let parent = select;
    if (group) {
      if (!bankGroups.has(group)) {
        const set = node("optgroup");
        set.label = group;
        bankGroups.set(group, set);
        select.append(set);
      }
      parent = bankGroups.get(group);
    }
    parent.append(new Option(name, catalogRevision + " " + index));
  });
}

function updatePresetStatus(data) {
  const select = byId("preset-select");
  const presetName = data.presetName || "Working Patch";
  select.options[0].textContent = data.preset >= 0 ? "Working Patch" : presetName;
  select.value = data.preset >= 0 ? catalogRevision + " " + data.preset : "";
  select.title = presetName;
  select.disabled = busy || !config.presets.length;
  for (const key of ["previous", "next"]) byId("preset-" + key).disabled = select.disabled;
  byId("preset-working").disabled = busy || !data.working;
  for (const key of ["open", "save", "refreshPresets"]) byId("preset-" + key).disabled = busy;
  byId("preset-current").textContent = presetName;
  const status = byId("editor-status");
  if (data.error || busy || status.dataset.error !== "true") status.textContent = data.error || (busy ? "Changing preset…" : "");
  status.dataset.error = String(Boolean(data.error) || (status.dataset.error === "true" && !busy));
}

function presetCommand(command) {
  if (busy || !ready) return;
  stopGesture();
  byId("preset-file").open = false;
  const status = byId("editor-status");
  status.textContent = "";
  delete status.dataset.error;
  send(command);
}

function usePresetActions() {
  byId("preset-select").addEventListener("change", event => presetCommand(event.target.value ? "preset " + event.target.value : "working"));
  for (const cmd of ["previous", "next", "open", "save", "working", "refreshPresets"]) {
    byId("preset-" + cmd).addEventListener("click", () => presetCommand(cmd));
  }
  document.addEventListener("click", event => {
    const file = byId("preset-file");
    if (file.open && !file.contains(event.target)) file.open = false;
  });
  byId("preset-file").addEventListener("keydown", event => {
    if (event.key === "Escape") {
      byId("preset-file").open = false;
      byId("preset-file").querySelector("summary").focus();
    }
  });
}

function applyValues(data) {
  busy = data.busy === true;
  if (data.cancelGesture || (editRevision !== undefined && data.revision !== undefined && data.revision !== editRevision)) forgetGesture();
  if (data.revision !== undefined) editRevision = data.revision;
  if (Number.isSafeInteger(data.catalogRevision)) catalogRevision = data.catalogRevision;
  if (busy) stopGesture();
  if (Array.isArray(data.presets)) {
    config.presets = data.presets;
    configurePresets();
  }
  const changed = [];
  for (const [id, value, text] of data.items ?? []) {
    const previous = values.get(id);
    if (activeGesture?.id === id && Math.abs(value - activeGesture.next) >= 1e-6) continue;
    if (previous?.[0] === value && previous?.[1] === text) continue;
    values.set(id, [value, text]);
    changed.push(id);
  }
  if (data.previews) Object.assign(previews, data.previews);
  const aliases = [["waveA","oscA"], ["waveB","oscB"], ["modA","modA"], ["modB","modB"],
    ["filterA","filterA"], ["filterB","filterB"], ["envA","envA"], ["envB","envB"], ["envF","envF"]];
  for (const [key, target] of aliases) {
    if (data[key]) previews[target] = data[key];
  }
  if (data.ottMeters) ottMeters = data.ottMeters;
  const source = config.context?.source ?? groupParams("source")[0];
  const isRef = source !== undefined && read(source) >= .5 && config.context?.referenceAvailable !== false;
  const needsLayout = !ready || reference !== isRef || changed.includes(config.context?.rateMacroEnabled);
  reference = isRef;
  if (needsLayout) {
    if (activeGesture) stopGesture();
    renderInstrument();
  }
  for (const id of changed) paintParam(id);
  if (!needsLayout && changed.some(id => groupParams("routes").includes(id))) paintRoutes();
  if (fxCards.length) {
    if (changed.some(id => config.modules.some(effect => effect.order === id))) updateFxOrder();
    if (changed.some(id => config.modules.some(effect => effect.power === id))) updateFxVisibility();
  }
  updatePresetStatus(data);
  drawPreviews();
  paintOttMeters();
  if (!ready) {
    ready = true;
    document.body.dataset.ready = "true";
    send("painted");
  }
}

for (const name of ["synth", "effects", "modulation"]) byId("page-" + name).addEventListener("click", () => showPage(name));
byId("native").addEventListener("click", () => { stopGesture(); send("native"); });
byId("active-only").addEventListener("click", event => {
  activeOnly = !activeOnly;
  event.currentTarget.setAttribute("aria-pressed", String(activeOnly));
  updateFxVisibility();
});
window.addEventListener("blur", stopGesture);
usePresetActions();

bridge?.addEventListener("message", ({data}) => {
  if (data.type === "config") {
    config = data;
    groups = new Map(data.groups.map(group => [group.key, group]));
    configurePresets();
    const source = config.context?.source ?? groupParams("source")[0];
    if (source !== undefined) byId("source-bank").replaceChildren(makeControl(source));
  } else if (data.type === "values" && config) applyValues(data);
  else if (data.type === "ottMeters" && config) {
    ottMeters = data.bands;
    paintOttMeters();
  }
});
send("ready");

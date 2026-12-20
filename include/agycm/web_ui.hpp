// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (c) 2026 Anton Maurer
#pragma once

#include <string_view>

namespace agycm {

inline constexpr std::string_view kWebUiHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width, initial-scale=1" />
<title>Antigravity Custom Models</title>
<script src="/preload.js"></script>
<style>
  :root {
    --bg: var(--background, #0f1117);
    --surface: var(--card, #171a23);
    --surface-2: var(--secondary, #1f2430);
    --border-c: var(--border, #2c3345);
    --text: var(--foreground, #e6eaf2);
    --muted: var(--muted-foreground, #939db4);
    --accent: var(--primary, #5b8cff);
    --accent-fg: var(--primary-foreground, #ffffff);
    --accent-hover: #4778f5;
    --ok: #38c172;
    --warn: #f59e0b;
    --danger: var(--error, #ef4444);
    --radius: 10px;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 0;
    font-family: var(--font-family, -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Inter, sans-serif);
    font-size: 13px; color: var(--text); background: var(--bg);
    line-height: 1.45;
  }
  .app { padding: 16px; max-width: 980px; margin: 0 auto; }
  header {
    display: flex; align-items: center; justify-content: space-between;
    gap: 12px; flex-wrap: wrap; margin-bottom: 14px; padding-bottom: 12px;
    border-bottom: 1px solid var(--border-c);
  }
  h1 { font-size: 16px; margin: 0; display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
  .badge {
    font-size: 11px; padding: 2px 8px; border-radius: 999px;
    background: var(--surface-2); border: 1px solid var(--border-c); color: var(--muted);
  }
  .badge.ok { color: var(--ok); border-color: rgba(56,193,114,.4); background: rgba(56,193,114,.12); }
  .badge.accent { color: var(--accent); border-color: rgba(91,140,255,.4); background: rgba(91,140,255,.12); }
  .badge.danger { color: var(--danger); border-color: rgba(239,68,68,.45); background: rgba(239,68,68,.12); }
  .banner {
    display: flex; align-items: center; justify-content: space-between; gap: 10px;
    padding: 10px 12px; margin-bottom: 12px; border-radius: 8px;
    border: 1px solid rgba(239,68,68,.45); background: rgba(239,68,68,.12); color: var(--text);
  }
  .card {
    background: var(--surface); border: 1px solid var(--border-c);
    border-radius: var(--radius); padding: 14px; margin-bottom: 14px;
  }
  .card.highlight {
    border-color: rgba(91,140,255,.55);
    box-shadow: 0 0 0 1px rgba(91,140,255,.2) inset;
  }
  .card h2 { font-size: 14px; margin: 0 0 8px 0; display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  .muted { color: var(--muted); font-size: 12px; }
  .row { display: flex; gap: 10px; flex-wrap: wrap; align-items: center; margin-top: 8px; }
  .grid2 { display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr)); gap: 10px; margin-top: 8px; }
  label { display: flex; flex-direction: column; gap: 4px; font-size: 12px; color: var(--muted); }
  label.inline { flex-direction: row; align-items: center; gap: 8px; color: var(--text); font-size: 13px; cursor: pointer; }
  input[type=text], input[type=password], input[type=number], select {
    background: var(--surface-2); color: var(--text);
    border: 1px solid var(--border-c); border-radius: 6px;
    padding: 7px 9px; font-size: 13px; width: 100%;
  }
  input[type=checkbox] { width: 16px; height: 16px; accent-color: var(--accent); cursor: pointer; }
  button {
    background: var(--surface-2); color: var(--text);
    border: 1px solid var(--border-c); border-radius: 6px;
    padding: 7px 12px; font-size: 12px; font-weight: 600; cursor: pointer;
  }
  button:hover { border-color: var(--accent); }
  button:disabled { opacity: 0.55; cursor: not-allowed; }
  button.primary { background: var(--accent); border-color: var(--accent); color: var(--accent-fg); }
  button.primary:hover { background: var(--accent-hover); }
  button.danger { color: var(--danger); border-color: rgba(239,68,68,.4); }
  table { width: 100%; border-collapse: collapse; margin-top: 8px; font-size: 12px; }
  th, td { text-align: left; padding: 6px 8px; border-bottom: 1px solid var(--border-c); }
  th { color: var(--muted); font-weight: 600; }
  .provider-box {
    background: var(--surface-2); border: 1px solid var(--border-c);
    border-radius: 8px; padding: 10px; margin-top: 10px;
  }
  .toast {
    position: fixed; bottom: 16px; right: 16px; padding: 10px 14px;
    border-radius: 8px; background: var(--surface); border: 1px solid var(--accent);
    color: var(--text); display: none; z-index: 99; max-width: 380px;
    box-shadow: 0 8px 24px rgba(0,0,0,.35);
  }
  .tabs { display: flex; gap: 6px; margin-bottom: 14px; flex-wrap: wrap; }
  .tab { padding: 6px 12px; border-radius: 6px; background: var(--surface); border: 1px solid var(--border-c); cursor: pointer; }
  .tab.active { background: var(--accent); border-color: var(--accent); color: var(--accent-fg); }
  .hidden { display: none !important; }
  code { font-family: var(--editor-font-family, ui-monospace, SFMono-Regular, Menlo, monospace); font-size: 12px; }
  .badge.warn { color: var(--warn); border-color: rgba(245,158,11,.45); background: rgba(245,158,11,.12); }
  .monitor-section-title { font-size: 12px; font-weight: 700; color: var(--muted, #939db4); text-transform: uppercase; letter-spacing: .04em; margin: 12px 0 6px; }
  .stat-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 8px; }
  .stat { background: var(--surface-2, #111827); border: 1px solid var(--border-c, #2a3550); border-radius: 8px; padding: 8px 10px; min-width: 0; color: var(--text-color, #e6edf7); }
  .stat-label { color: var(--muted, #939db4); font-size: 11px; }
  .stat-value { font-size: 16px; font-weight: 700; margin-top: 2px; overflow-wrap: anywhere; color: var(--text-color, #e6edf7); }
  .stat-hint { color: var(--muted, #939db4); font-size: 10px; margin-top: 2px; }
  .monitor-info { display: grid; grid-template-columns: repeat(auto-fit, minmax(210px, 1fr)); gap: 8px; }
  .monitor-info-item { background: var(--surface-2, #111827); border: 1px solid var(--border-c, #2a3550); border-radius: 8px; padding: 8px 10px; min-width: 0; overflow-wrap: anywhere; color: var(--text-color, #e6edf7); }
  .reasoning-box { background: var(--surface-2, #111827); border: 1px solid var(--border-c, #2a3550); border-radius: 8px; padding: 10px; margin: 6px 0 0; max-height: 280px; overflow: auto; white-space: pre-wrap; word-break: break-word; font-size: 12px; line-height: 1.45; color: var(--text-color, #e6edf7); }
  #monitorCard, #monitorCard .muted, #monitorCard select, #monitorCard option, #monitorCard pre { color: var(--text-color, #e6edf7); }
  #monitorCard .muted, #monitorCard .stat-label, #monitorCard .stat-hint, #monitorCard .monitor-section-title { color: var(--muted, #939db4); }
  #monitorCard select, #monitorCard option { background: var(--input-bg, #0f1523); }
</style>
</head>
<body>
<div class="app">
<header>
  <h1>Antigravity Custom Models <span class="badge accent">C++26</span> <span id="healthBadge" class="badge">Connecting...</span></h1>
  <div class="row" style="margin:0">
    <button type="button" onclick="refreshAll()">Refresh</button>
    <button type="button" onclick="syncAntigravity()">Sync Antigravity</button>
    <button type="button" id="saveBtn" class="primary" onclick="saveConfig()">Save &amp; Apply</button>
  </div>
</header>

<div id="errorBanner" class="banner hidden" role="alert">
  <span id="errorBannerText"></span>
  <button type="button" onclick="refreshAll()">Retry</button>
</div>

<div class="tabs">
  <button type="button" class="tab active" data-tab="subagents" onclick="switchTab('subagents')">Subagents</button>
  <button type="button" class="tab" data-tab="providers" onclick="switchTab('providers')">Providers &amp; Models</button>
  <button type="button" class="tab" data-tab="activity" onclick="switchTab('activity')">Activity &amp; Status</button>
</div>

<!-- TAB 1: SUBAGENTS (Primary Feature) -->
<section id="tab-subagents">
  <div class="card highlight">
    <h2>
      Force All Subagents to Custom Model
      <span id="subagentBadge" class="badge">Off</span>
    </h2>
    <p class="muted" style="margin:0 0 10px 0">
      When enabled, every Antigravity subagent (<code>research</code>, <code>browser</code>, <code>self</code>, <code>swarm</code>, <code>run-workflow</code>, <code>boost</code>, <code>teamwork</code>, <code>find-skills</code>, and custom subagents) is routed to your chosen OpenAI/Anthropic-compatible model &mdash; even when the parent conversation runs on a native Gemini or Claude model.
    </p>
    <label class="inline" style="margin-bottom:10px">
      <input type="checkbox" id="forceAllSubagents" onchange="updateSubagentBadge();markDirty()" />
      <strong>Route ALL subagents to custom model</strong>
    </label>
    <div class="grid2">
      <label>
        Default Subagent Custom Model
        <select id="defaultSubagentModel" onchange="markDirty()"></select>
      </label>
      <label>
        Default Subagent Effort
        <select id="defaultSubagentEffort" onchange="markDirty()">
          <option value="">Model default</option>
          <option value="off">Off</option>
          <option value="minimal">Minimal</option>
          <option value="low">Low</option>
          <option value="medium">Medium</option>
          <option value="high">High</option>
          <option value="xhigh">Extra High</option>
          <option value="max">Max</option>
        </select>
      </label>
    </div>
    <div class="row" style="margin-top:12px">
      <label class="inline">
        <input type="checkbox" id="interceptCloudCodeSubagents" onchange="markDirty()" />
        Intercept subagents from native CloudCode parent models
      </label>
      <label class="inline">
        <input type="checkbox" id="injectInvokeSubagentBridge" onchange="markDirty()" />
        Enable deterministic <code>invoke_subagent</code> bridge &amp; custom model selector
      </label>
    </div>
  </div>

  <div class="card">
    <h2>Per-Subagent Mode Overrides (Optional)</h2>
    <p class="muted" style="margin:0">Leave a mode empty to use the Default Subagent Custom Model above.</p>
    <table>
      <thead>
        <tr><th>Subagent Mode</th><th>Override Model</th><th>Effort</th></tr>
      </thead>
      <tbody id="perModeBody"></tbody>
    </table>
  </div>
</section>

<!-- TAB 2: PROVIDERS & MODELS -->
<section id="tab-providers" class="hidden">
  <div class="card">
    <h2>Add Provider (OpenAI / Anthropic Compatible)</h2>
    <div class="grid2">
      <label>
        Preset
        <select id="presetSelect" onchange="applyPreset()">
          <option value="">-- Loading presets... --</option>
        </select>
      </label>
      <label>
        Provider ID
        <input type="text" id="newProvId" placeholder="e.g. deepseek or openrouter" />
      </label>
      <label>
        API Protocol
        <select id="newProvApi">
          <option value="openai-compatible">OpenAI Chat Completions (/v1/chat/completions)</option>
          <option value="openai-responses">OpenAI Responses API (/v1/responses)</option>
          <option value="anthropic-messages">Anthropic Messages API (/v1/messages)</option>
        </select>
      </label>
      <label>
        Base URL
        <input type="text" id="newProvUrl" placeholder="https://api.openai.com/v1" />
      </label>
      <label>
        API Key (stored locally 0600)
        <input type="password" id="newProvKey" placeholder="sk-..." />
      </label>
      <label>
        Or Environment Variable
        <input type="text" id="newProvKeyEnv" placeholder="OPENAI_API_KEY" />
      </label>
      <label>
        Initial Model ID
        <input type="text" id="newModelId" placeholder="e.g. deepseek-flash or claude-sonnet-4-5" onchange="autofillModelLimits()" />
      </label>
      <label>
        Display Name
        <input type="text" id="newModelName" placeholder="Optional label in picker" />
      </label>
      <label>
        Context Window (tokens)
        <input type="number" id="newModelCtx" min="1024" step="1024" value="200000" />
      </label>
      <label>
        Max Output Tokens
        <input type="number" id="newModelMaxOut" min="256" step="1024" value="16384" />
      </label>
    </div>
    <div class="row">
      <label class="inline"><input type="checkbox" id="newModelReasoning" /> Reasoning / Thinking</label>
      <label class="inline"><input type="checkbox" id="newModelImages" /> Vision (Images)</label>
      <label class="inline"><input type="checkbox" id="newProvPreserveReasoning" /> Preserve <code>reasoning_content</code></label>
      <button type="button" id="addProviderBtn" class="primary" onclick="addProvider()">+ Add Provider &amp; Model</button>
    </div>
  </div>

  <div class="card">
    <h2>Configured Providers &amp; Models</h2>
    <div id="providersList"></div>
  </div>

  <div class="card">
    <h2>Antigravity Integration Options</h2>
    <div class="row">
      <label class="inline"><input type="checkbox" id="unlockOrchestrator" onchange="markDirty()" /> Unlock Orchestrator mode with custom models</label>
      <label class="inline"><input type="checkbox" id="promptCacheControl" onchange="markDirty()" /> Enable Anthropic prompt cache breakpoints</label>
      <label class="inline"><input type="checkbox" id="fallbackEnabled" onchange="markDirty()" /> Enable fallback chain</label>
    </div>
  </div>
</section>

<!-- TAB 3: ACTIVITY & STATUS -->
<section id="tab-activity" class="hidden">
  <div class="card">
    <h2>Gateway Status <div class="row" style="margin:0"><button type="button" onclick="resetFailover()">Reset Failover</button><button type="button" onclick="refreshAll()">Refresh</button></div></h2>
    <div id="statusSummary" class="muted">Loading...</div>
    <div id="rpmSummary" class="muted" style="margin-top:8px"></div>
    <div id="failoverSummary" class="muted" style="margin-top:8px"></div>
  </div>
  <div class="card" id="monitorCard">
    <h2>
      Live Traffic &amp; Chat Monitor
      <span id="monitorStatusBadge" class="badge">Loading...</span>
    </h2>
    <div class="row" style="margin-top:0">
      <label style="flex:1; min-width:240px">
        Chat scope (all chats vs selected chat)
        <select id="monitorChatSelect" onchange="onMonitorChatChange()">
          <option value="">Auto - latest active chat</option>
        </select>
      </label>
    </div>
    <div class="monitor-section-title">All chats</div>
    <div class="stat-grid" id="monitorAllStats"></div>
    <div class="monitor-section-title">Spend rates (EUR, estimated)</div>
    <div class="muted" style="margin-bottom:6px">Rates are estimated from observed usage and your local price inputs (stored in this browser only). No pricing is guessed.</div>
    <div class="row" style="margin-top:0">
      <label>EUR / 1M input tokens <input id="priceInPerM" type="number" min="0" step="0.000001" value="0" oninput="onSpendPriceChange()"></label>
      <label>EUR / 1M output tokens <input id="priceOutPerM" type="number" min="0" step="0.000001" value="0" oninput="onSpendPriceChange()"></label>
      <label>EUR / 1M reasoning tokens <input id="priceReasonPerM" type="number" min="0" step="0.000001" value="0" oninput="onSpendPriceChange()"></label>
      <label>EUR / 1M cache-read tokens <input id="priceCachePerM" type="number" min="0" step="0.000001" value="0" oninput="onSpendPriceChange()"></label>
      <label>EUR / image <input id="priceImage" type="number" min="0" step="0.000001" value="0" oninput="onSpendPriceChange()"></label>
      <label>USD→EUR FX rate <input id="priceFxUsdEur" type="number" min="0" step="0.000001" value="1" oninput="onSpendPriceChange()"></label>
      <label>VAT % <input id="priceVatPct" type="number" min="0" step="0.01" value="0" oninput="onSpendPriceChange()"></label>
    </div>
    <div id="monitorSpendSource" class="muted" style="margin:4px 0 6px">Auto-price: waiting for Koi model...</div>
    <div class="stat-grid" id="monitorSpendStats"></div>
    <div class="monitor-section-title">Peak output tok/s (recent 60s rate, sampled)</div>
    <div class="stat-grid" id="monitorPeakStats"></div>
    <div class="monitor-section-title">Selected chat info (selected vs actually working model)</div>
    <div id="monitorChatInfo" class="muted">No custom-model traffic yet.</div>
    <div class="stat-grid" id="monitorChatStats" style="margin-top:8px"></div>
    <div class="monitor-section-title">
      Streamed reasoning
      <span class="muted" style="text-transform:none; letter-spacing:0">(captured in memory only; never written to disk)</span>
    </div>
    <div id="monitorReasoningMeta" class="muted"></div>
    <pre id="monitorReasoning" class="reasoning-box">No reasoning captured yet.</pre>
  </div>
  <div class="card">
    <h2>Recent Custom-Model Requests <button type="button" onclick="resetMetrics()">Reset Stats</button></h2>
    <table>
      <thead>
        <tr><th>Target Model</th><th>Route</th><th>Subagent</th><th>Status</th><th>Tokens (In/Out)</th><th>Latency</th></tr>
      </thead>
      <tbody id="recentBody"></tbody>
    </table>
  </div>
</section>

<div id="toast" class="toast"></div>
</div>

<script>
const MODES = ['research','browser','self','swarm','run-workflow','boost','teamwork','find-skills','image-generator'];

function makeDefaultConfig() {
  return {
    server: { host: '127.0.0.1', port: 24190, upstreamTimeoutSec: 180, allowInsecureLan: false, maxConcurrent: 32, maxRpm: 120 },
    routing: {
      defaultModel: '', tierMap: {}, backgroundGuard: false, backgroundModel: '', backgroundEffort: 'minimal',
      compactionEffort: '', multimodalAutoRoute: false, multimodalModel: '', promptCacheControl: true,
      fallbackEnabled: true, fallbackOrder: [], fallbackOnStatuses: [],
      subagents: {
        forceAllSubagents: false, defaultModel: '', defaultEffort: '',
        interceptCloudCodeSubagents: true, injectInvokeSubagentBridge: true, perMode: {}
      }
    },
    antigravity: { modelPrefix: '', unlockOrchestrator: false, vscodeExtension: false, extraOrchestrators: [], settingsPath: '', hubSettingsPath: '', ideSettingsPath: '' },
    providers: []
  };
}

let CFG = makeDefaultConfig();
let CFG_LOADED = false;
let DIRTY = false;
let PRESETS = [];

function ensureConfigShape(cfg) {
  const base = makeDefaultConfig();
  const c = (cfg && typeof cfg === 'object') ? cfg : base;
  c.server = { ...base.server, ...(c.server || {}) };
  c.routing = { ...base.routing, ...(c.routing || {}) };
  c.routing.subagents = { ...base.routing.subagents, ...(c.routing.subagents || {}) };
  if (!c.routing.subagents.perMode || typeof c.routing.subagents.perMode !== 'object') {
    c.routing.subagents.perMode = {};
  }
  c.antigravity = { ...base.antigravity, ...(c.antigravity || {}) };
  if (!Array.isArray(c.providers)) c.providers = [];
  return c;
}

function esc(v) {
  return String(v ?? '')
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

function hasSidecarBridge() {
  return !!(window.sidecar && typeof window.sidecar.fetch === 'function');
}

function isSidecarEnv() {
  if (hasSidecarBridge()) return true;
  if (typeof window.__ANTIGRAVITY_SIDECAR_CONFIG__ === 'object' && window.__ANTIGRAVITY_SIDECAR_CONFIG__) return true;
  if (typeof window.__ANTIGRAVITY_SIDECAR_SEARCH__ === 'string' && window.__ANTIGRAVITY_SIDECAR_SEARCH__) return true;
  return new URLSearchParams(location.search).has('token');
}

function apiUrl(path) {
  return (isSidecarEnv() ? '/api' : '/api/v1') + path;
}

async function apiJson(path, opts = {}) {
  const url = apiUrl(path);
  let res;
  if (hasSidecarBridge()) {
    res = await window.sidecar.fetch(url, opts);
  } else {
    const tok = new URLSearchParams(location.search).get('token');
    const finalUrl = tok ? (url + (url.includes('?') ? '&' : '?') + 'token=' + encodeURIComponent(tok)) : url;
    res = await window.fetch(finalUrl, opts);
  }
  const text = await res.text();
  let data = {};
  try { data = text ? JSON.parse(text) : {}; } catch { data = { error: text || ('HTTP ' + res.status) }; }
  return { ok: res.ok && !data.offline, status: res.status, data };
}

function showError(msg) {
  const b = document.getElementById('errorBanner');
  document.getElementById('errorBannerText').textContent = msg;
  b.classList.remove('hidden');
}

function clearError() {
  document.getElementById('errorBanner').classList.add('hidden');
}

function markDirty(flag = true) {
  DIRTY = flag;
  const btn = document.getElementById('saveBtn');
  if (btn) btn.textContent = DIRTY ? 'Save & Apply *' : 'Save & Apply';
}

function toast(msg) {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.style.display = 'block';
  clearTimeout(window._toastTimer);
  window._toastTimer = setTimeout(() => { el.style.display = 'none'; }, 4000);
}

function switchTab(name) {
  for (const id of ['subagents','providers','activity']) {
    document.getElementById('tab-' + id).classList.toggle('hidden', id !== name);
  }
  document.querySelectorAll('.tab').forEach(btn => btn.classList.toggle('active', btn.dataset.tab === name));
}

function allEnabledModelRefs() {
  const refs = [];
  for (const p of (CFG.providers || [])) {
    if (!p.enabled) continue;
    for (const m of (p.models || [])) {
      if (!m.enabled) continue;
      refs.push({ ref: `${p.id}/${m.id}`, label: `${m.name || m.id} (${p.id})` });
    }
  }
  return refs;
}

function populateModelSelect(selectEl, currentVal, emptyLabel) {
  const refs = allEnabledModelRefs();
  selectEl.innerHTML = '';
  const opt0 = document.createElement('option');
  opt0.value = '';
  opt0.textContent = emptyLabel;
  selectEl.appendChild(opt0);
  let found = currentVal === '';
  for (const r of refs) {
    const o = document.createElement('option');
    o.value = r.ref;
    o.textContent = r.label;
    if (r.ref === currentVal) { o.selected = true; found = true; }
    selectEl.appendChild(o);
  }
  if (!found && currentVal) {
    const o = document.createElement('option');
    o.value = currentVal;
    o.textContent = currentVal + ' (configured)';
    o.selected = true;
    selectEl.appendChild(o);
  }
}

function updateSubagentBadge() {
  const on = document.getElementById('forceAllSubagents').checked;
  const b = document.getElementById('subagentBadge');
  b.textContent = on ? 'ACTIVE' : 'Off';
  b.className = on ? 'badge ok' : 'badge';
}

function renderSubagents() {
  const sub = CFG.routing.subagents;
  document.getElementById('forceAllSubagents').checked = !!sub.forceAllSubagents;
  document.getElementById('interceptCloudCodeSubagents').checked = sub.interceptCloudCodeSubagents !== false;
  document.getElementById('injectInvokeSubagentBridge').checked = sub.injectInvokeSubagentBridge !== false;
  populateModelSelect(document.getElementById('defaultSubagentModel'), sub.defaultModel || '', '-- First enabled custom model --');
  document.getElementById('defaultSubagentEffort').value = sub.defaultEffort || '';
  updateSubagentBadge();

  const tbody = document.getElementById('perModeBody');
  tbody.innerHTML = '';
  for (const mode of MODES) {
    const entry = (sub.perMode && sub.perMode[mode]) || { model: '', effort: '' };
    const tr = document.createElement('tr');
    tr.innerHTML = `<td><code>${esc(mode)}</code></td><td><select data-mode-model="${esc(mode)}" onchange="markDirty()"></select></td><td>
      <select data-mode-effort="${esc(mode)}" onchange="markDirty()">
        <option value="">Default</option>
        <option value="off">Off</option>
        <option value="minimal">Minimal</option>
        <option value="low">Low</option>
        <option value="medium">Medium</option>
        <option value="high">High</option>
        <option value="xhigh">Extra High</option>
        <option value="max">Max</option>
      </select></td>`;
    tbody.appendChild(tr);
    populateModelSelect(tr.querySelector(`[data-mode-model="${mode}"]`), entry.model || '', '(Use default subagent model)');
    tr.querySelector(`[data-mode-effort="${mode}"]`).value = entry.effort || '';
  }
}

function formatTokens(n) {
  const v = Number(n) || 0;
  if (v <= 0) return '-';
  if (v >= 1000000 && (v % 1000000 === 0 || v === 1048576)) return (v === 1048576 ? '1M' : (v / 1000000) + 'M');
  if (v >= 1000000) return (v / 1000000).toFixed(1).replace(/\.0$/, '') + 'M';
  if (v >= 1024 && v % 1024 === 0) return (v / 1024) + 'k';
  if (v >= 1000) return Math.round(v / 1000) + 'k';
  return String(v);
}

function isRefuselessTarget(provId, baseUrl) {
  const id = (provId || '').toLowerCase();
  const url = (baseUrl || '').toLowerCase();
  return url.includes('refuseless.com') || id === 'refuseless' || id.startsWith('refuseless-') || id.startsWith('refuseless_');
}

function isKoicomputeTarget(provId, baseUrl) {
  const id = (provId || '').toLowerCase();
  const url = (baseUrl || '').toLowerCase();
  return url.includes('koicompute.co') || id === 'koicompute' || id === 'koi' ||
    id.startsWith('koicompute-') || id.startsWith('koicompute_') || id.startsWith('koi-') || id.startsWith('koi_');
}

function isDeepSeekTarget(provId, baseUrl, modelId) {
  const id = (provId || '').toLowerCase();
  const url = (baseUrl || '').toLowerCase();
  const mid = (modelId || '').toLowerCase();
  return url.includes('deepseek.com') || id === 'deepseek' || id.startsWith('deepseek-') || mid.startsWith('deepseek-');
}

function knownModelSpec(provId, baseUrl, modelId) {
  const mid = (modelId || '').toLowerCase().trim();
  if (isRefuselessTarget(provId, baseUrl)) {
    const isStoryteller = mid === 'gemma-4-26b-storyteller';
    const maxOut = mid === 'deepseek-v4.1-flash-fast' ? 262144
      : mid === 'minimax-m3.1-flash' ? 512000
      : (mid === 'qwen4-35b' || mid === 'qwen4-35b-abliterated') ? 66560
      : 131072;
    const wideEfforts = ['deepseek-v4.1-flash-1214', 'deepseek-v4.1-flash-abliterated', 'deepseek-v4.1-flash-abliterated-fast', 'ergo-1.0', 'kimi-k3.1-pro', 'kimi-k3.1-pro-abliterated'].includes(mid);
    return {
      contextWindow: isStoryteller ? 262144 : 1048576,
      maxOutputTokens: maxOut,
      defaultMaxOutput: maxOut,
      reasoning: !isStoryteller,
      supportsImages: mid !== 'glm-5.3-abliterated',
      preserveReasoning: true,
      thinking: {
        mode: isStoryteller ? 'off' : 'enabled',
        defaultLevel: isStoryteller ? 'off' : 'max',
        efforts: isStoryteller ? [] : (wideEfforts ? ['low', 'medium', 'high', 'xhigh', 'max'] : ['low', 'high', 'max']),
        budgetTokens: 0
      }
    };
  }
  if (isKoicomputeTarget(provId, baseUrl)) {
    const is1M = mid === 'z-ai/glm-5.4' || mid === 'z-ai/glm-5.3';
    return {
      contextWindow: is1M ? 1000000 : 1048576,
      maxOutputTokens: 131072,
      defaultMaxOutput: 131072,
      reasoning: true,
      supportsImages: mid !== 'z-ai/glm-5.3',
      preserveReasoning: true,
      thinking: {
        mode: 'enabled',
        defaultLevel: 'max',
        efforts: ['low', 'medium', 'high', 'xhigh', 'max'],
        budgetTokens: 0
      }
    };
  }
  if (isDeepSeekTarget(provId, baseUrl, mid)) {
    const isPro = mid.includes('v4-pro') || mid === 'deepseek-reasoner';
    return {
      contextWindow: 1000000,
      maxOutputTokens: 393216,
      defaultMaxOutput: 65536,
      reasoning: true,
      supportsImages: !isPro,
      preserveReasoning: true,
      thinking: { mode: 'enabled', defaultLevel: 'high', efforts: ['low', 'high', 'max'], budgetTokens: 0 }
    };
  }
  if (mid.startsWith('claude-')) {
    return {
      contextWindow: 200000,
      maxOutputTokens: 64000,
      defaultMaxOutput: 16384,
      reasoning: true,
      supportsImages: true,
      preserveReasoning: false,
      thinking: { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low', 'medium', 'high'], budgetTokens: 0 }
    };
  }
  if (mid.startsWith('gpt-5') || mid.startsWith('o3') || mid.startsWith('o4')) {
    return {
      contextWindow: 400000,
      maxOutputTokens: 128000,
      defaultMaxOutput: 16384,
      reasoning: true,
      supportsImages: true,
      preserveReasoning: false,
      thinking: { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low', 'medium', 'high'], budgetTokens: 0 }
    };
  }
  return null;
}

function renderProviders() {
  const container = document.getElementById('providersList');
  container.innerHTML = '';
  if (!CFG.providers || CFG.providers.length === 0) {
    container.innerHTML = '<p class="muted">No providers configured yet. Add an OpenAI-compatible or Anthropic-compatible provider above.</p>';
  } else {
    CFG.providers.forEach((p, pi) => {
      const div = document.createElement('div');
      div.className = 'provider-box';
      const modelsHtml = (p.models || []).map((m, mi) => `
        <tr>
          <td><input type="checkbox" ${m.enabled ? 'checked' : ''} onchange="toggleModelEnabled(${pi},${mi},this.checked)" /></td>
          <td><strong>${esc(m.name || m.id)}</strong><br><span class="muted">${esc(p.id)}/${esc(m.id)}</span></td>
          <td>${m.reasoning ? 'Thinking' : 'Standard'}${m.supportsImages ? ' &middot; Vision' : ''}</td>
          <td>${esc(formatTokens(m.contextWindow || 200000))} / ${esc(formatTokens(m.maxOutputTokens || 16384))}</td>
          <td style="white-space:nowrap">
            <button type="button" onclick="toggleEditModel(${pi},${mi})">Edit</button>
            <button type="button" class="danger" onclick="removeModel(${pi},${mi})">Remove</button>
          </td>
        </tr>
        <tr id="edit-model-row-${pi}-${mi}" class="hidden">
          <td colspan="5">
            <div class="row" style="margin:4px 0">
              <label style="flex:1;min-width:120px">Context Window<input type="number" id="edit-ctx-${pi}-${mi}" min="1024" step="1024" value="${Number(m.contextWindow || 200000)}" /></label>
              <label style="flex:1;min-width:120px">Max Output<input type="number" id="edit-maxout-${pi}-${mi}" min="256" step="1024" value="${Number(m.maxOutputTokens || 16384)}" /></label>
              <label style="flex:1;min-width:120px">Default Output<input type="number" id="edit-defout-${pi}-${mi}" min="256" step="1024" value="${Number(m.defaultMaxOutput || 16384)}" /></label>
              <label class="inline"><input type="checkbox" id="edit-reason-${pi}-${mi}" ${m.reasoning ? 'checked' : ''} /> Thinking</label>
              <label class="inline"><input type="checkbox" id="edit-img-${pi}-${mi}" ${m.supportsImages ? 'checked' : ''} /> Vision</label>
              <button type="button" class="primary" onclick="commitEditModel(${pi},${mi})">Save</button>
            </div>
          </td>
        </tr>`).join('');
      const keyStatus = p.apiKeyEnv ? `env:${p.apiKeyEnv}` : (p.apiKey ? 'key saved' : 'no key');
      div.innerHTML = `
        <div class="row" style="margin:0;justify-content:space-between">
          <div>
            <label class="inline">
              <input type="checkbox" ${p.enabled ? 'checked' : ''} onchange="toggleProviderEnabled(${pi},this.checked)" />
              <strong>${esc(p.name || p.id)}</strong>
              <span class="badge">${esc(p.api)}</span>
              <span class="badge">${esc(keyStatus)}</span>
              ${p.preserveReasoning ? '<span class="badge ok">reasoning_content</span>' : ''}
              <span class="muted">${esc(p.baseUrl)}</span>
            </label>
          </div>
          <div class="row" style="margin:0">
            <button type="button" onclick="discoverModels(${pi})">Fetch Models</button>
            <button type="button" onclick="testProvider(${pi})">Test</button>
            <button type="button" onclick="toggleInlineAddModel(${pi})">+ Model</button>
            <button type="button" class="danger" onclick="deleteProvider(${pi})">Delete</button>
          </div>
        </div>
        <div id="add-model-row-${pi}" class="row hidden" style="margin-top:8px">
          <input type="text" id="add-model-id-${pi}" placeholder="Model ID (e.g. deepseek-v4-pro)" style="flex:2;min-width:160px" />
          <input type="text" id="add-model-name-${pi}" placeholder="Display name (optional)" style="flex:1;min-width:120px" />
          <button type="button" class="primary" onclick="commitInlineAddModel(${pi})">Add</button>
        </div>
        <table><thead><tr><th>On</th><th>Model</th><th>Capabilities</th><th>Ctx / Max Out</th><th></th></tr></thead><tbody>${modelsHtml || '<tr><td colspan="5" class="muted">No models yet &mdash; click "+ Model" or "Fetch Models".</td></tr>'}</tbody></table>`;
      container.appendChild(div);
    });
  }

  document.getElementById('unlockOrchestrator').checked = !!CFG.antigravity.unlockOrchestrator;
  document.getElementById('promptCacheControl').checked = CFG.routing.promptCacheControl !== false;
  document.getElementById('fallbackEnabled').checked = CFG.routing.fallbackEnabled !== false;
}

function toggleEditModel(pi, mi) {
  const row = document.getElementById(`edit-model-row-${pi}-${mi}`);
  if (row) row.classList.toggle('hidden');
}

async function commitEditModel(pi, mi) {
  const prev = JSON.parse(JSON.stringify(CFG));
  const m = CFG.providers[pi].models[mi];
  const ctx = parseInt(document.getElementById(`edit-ctx-${pi}-${mi}`).value, 10);
  const maxOut = parseInt(document.getElementById(`edit-maxout-${pi}-${mi}`).value, 10);
  const defOut = parseInt(document.getElementById(`edit-defout-${pi}-${mi}`).value, 10);
  if (ctx > 0) m.contextWindow = ctx;
  if (maxOut > 0) m.maxOutputTokens = maxOut;
  if (defOut > 0) m.defaultMaxOutput = Math.min(defOut, m.maxOutputTokens || defOut);
  m.reasoning = document.getElementById(`edit-reason-${pi}-${mi}`).checked;
  m.supportsImages = document.getElementById(`edit-img-${pi}-${mi}`).checked;
  renderProviders();
  renderSubagents();
  if (!(await saveConfig(`Updated "${m.id}" limits & saved`))) {
    CFG = prev; renderProviders(); renderSubagents();
  }
}

function toggleProviderEnabled(pi, val) {
  CFG.providers[pi].enabled = !!val;
  renderSubagents();
  markDirty();
}

function toggleModelEnabled(pi, mi, val) {
  CFG.providers[pi].models[mi].enabled = !!val;
  renderSubagents();
  markDirty();
}

async function removeModel(pi, mi) {
  const prev = JSON.parse(JSON.stringify(CFG));
  CFG.providers[pi].models.splice(mi, 1);
  renderProviders();
  renderSubagents();
  if (!(await saveConfig('Model removed & saved'))) {
    CFG = prev; renderProviders(); renderSubagents();
  }
}

async function deleteProvider(pi) {
  const prev = JSON.parse(JSON.stringify(CFG));
  CFG.providers.splice(pi, 1);
  renderProviders();
  renderSubagents();
  if (!(await saveConfig('Provider deleted & saved'))) {
    CFG = prev; renderProviders(); renderSubagents();
  }
}

function applyPreset() {
  const id = document.getElementById('presetSelect').value;
  const pr = PRESETS.find(x => x.id === id);
  if (!pr) return;
  document.getElementById('newProvId').value = pr.id;
  document.getElementById('newProvApi').value = pr.api;
  document.getElementById('newProvUrl').value = pr.baseUrl;
  document.getElementById('newProvKeyEnv').value = pr.apiKeyEnv || '';
  document.getElementById('newModelId').value = pr.defaultModel || '';
  if (pr.contextWindow) document.getElementById('newModelCtx').value = pr.contextWindow;
  if (pr.maxOutputTokens) document.getElementById('newModelMaxOut').value = pr.maxOutputTokens;
  document.getElementById('newModelReasoning').checked = !!pr.reasoning;
  document.getElementById('newModelImages').checked = !!pr.supportsImages;
  document.getElementById('newProvPreserveReasoning').checked = !!pr.preserveReasoning;
}

function autofillModelLimits() {
  const spec = knownModelSpec(
    document.getElementById('newProvId').value,
    document.getElementById('newProvUrl').value,
    document.getElementById('newModelId').value
  );
  if (!spec) return;
  document.getElementById('newModelCtx').value = spec.contextWindow;
  document.getElementById('newModelMaxOut').value = spec.maxOutputTokens;
  document.getElementById('newModelReasoning').checked = spec.reasoning;
  document.getElementById('newModelImages').checked = spec.supportsImages;
  document.getElementById('newProvPreserveReasoning').checked = spec.preserveReasoning;
}

async function addProvider() {
  const btn = document.getElementById('addProviderBtn');
  try {
    if (!CFG_LOADED) {
      await refreshAll();
      if (!CFG_LOADED) {
        toast('Cannot connect to gateway — click Retry');
        return;
      }
    }
    const id = document.getElementById('newProvId').value.trim();
    const api = document.getElementById('newProvApi').value;
    const baseUrl = document.getElementById('newProvUrl').value.trim();
    const apiKey = document.getElementById('newProvKey').value.trim();
    const apiKeyEnv = document.getElementById('newProvKeyEnv').value.trim();
    const modelId = document.getElementById('newModelId').value.trim();
    const modelName = document.getElementById('newModelName').value.trim();
    if (!id || !baseUrl) {
      toast('Provider ID and Base URL are required');
      return;
    }
    btn.disabled = true;
    const prev = JSON.parse(JSON.stringify(CFG));
    const spec = knownModelSpec(id, baseUrl, modelId);
    const ctxInput = parseInt(document.getElementById('newModelCtx').value, 10);
    const maxOutInput = parseInt(document.getElementById('newModelMaxOut').value, 10);
    const ctx = (ctxInput > 0 && !(ctxInput === 200000 && spec)) ? ctxInput : (spec ? spec.contextWindow : 200000);
    const maxOut = (maxOutInput > 0 && !(maxOutInput === 16384 && spec)) ? maxOutInput : (spec ? spec.maxOutputTokens : 16384);
    const defOut = spec ? Math.min(spec.defaultMaxOutput, maxOut) : Math.min(16384, maxOut);
    const preserveReasoning = document.getElementById('newProvPreserveReasoning').checked || !!(spec && spec.preserveReasoning);
    const models = [];
    if (modelId) {
      models.push({
        id: modelId, name: modelName || modelId, alias: '', enabled: true, hidden: false,
        reasoning: document.getElementById('newModelReasoning').checked,
        supportsTools: true,
        supportsImages: document.getElementById('newModelImages').checked,
        supportsVideo: false, contextWindow: ctx, maxOutputTokens: maxOut, defaultMaxOutput: defOut,
        roles: [], thinking: spec ? spec.thinking : { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
      });
    }
    const existing = CFG.providers.find(p => p.id === id);
    if (existing) {
      existing.api = api;
      existing.baseUrl = baseUrl;
      existing.preserveReasoning = preserveReasoning;
      if (apiKey) existing.apiKey = apiKey;
      if (apiKeyEnv || !apiKey) existing.apiKeyEnv = apiKeyEnv;
      if (models.length) {
        const idx = (existing.models || []).findIndex(m => m.id === models[0].id);
        if (idx >= 0) existing.models[idx] = models[0];
        else existing.models.push(models[0]);
      }
    } else {
      CFG.providers.push({
        id, name: id, api, baseUrl, apiKey, apiKeyEnv, enabled: true,
        preserveReasoning, customHeaders: {}, models
      });
    }
    renderProviders();
    renderSubagents();
    const ok = await saveConfig(`Saved provider "${id}" & synced to Antigravity!`);
    if (ok) {
      document.getElementById('newProvKey').value = '';
      document.getElementById('newModelId').value = '';
      document.getElementById('newModelName').value = '';
    } else {
      CFG = prev;
      renderProviders();
      renderSubagents();
    }
  } catch (err) {
    showError('Add provider failed: ' + (err?.message || err));
    toast('Add provider failed: ' + (err?.message || err));
  } finally {
    btn.disabled = false;
  }
}

function toggleInlineAddModel(pi) {
  const row = document.getElementById('add-model-row-' + pi);
  if (row) row.classList.toggle('hidden');
}

async function commitInlineAddModel(pi) {
  try {
    const idEl = document.getElementById('add-model-id-' + pi);
    const nameEl = document.getElementById('add-model-name-' + pi);
    const id = (idEl?.value || '').trim();
    if (!id) { toast('Enter a model ID'); return; }
    const name = (nameEl?.value || '').trim() || id;
    const prev = JSON.parse(JSON.stringify(CFG));
    const prov = CFG.providers[pi];
    const spec = knownModelSpec(prov.id, prov.baseUrl, id);
    prov.models.push({
      id, name, alias: '', enabled: true, hidden: false,
      reasoning: spec ? spec.reasoning : false,
      supportsTools: true,
      supportsImages: spec ? spec.supportsImages : true,
      supportsVideo: false,
      contextWindow: spec ? spec.contextWindow : 200000,
      maxOutputTokens: spec ? spec.maxOutputTokens : 16384,
      defaultMaxOutput: spec ? spec.defaultMaxOutput : 16384,
      roles: [],
      thinking: spec ? spec.thinking : { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
    });
    renderProviders();
    renderSubagents();
    if (!(await saveConfig(`Added model "${id}" & saved`))) {
      CFG = prev; renderProviders(); renderSubagents();
    }
  } catch (err) {
    toast('Add model failed: ' + (err?.message || err));
  }
}

function collectFormIntoConfig() {
  CFG.routing.subagents.forceAllSubagents = document.getElementById('forceAllSubagents').checked;
  CFG.routing.subagents.defaultModel = document.getElementById('defaultSubagentModel').value;
  CFG.routing.subagents.defaultEffort = document.getElementById('defaultSubagentEffort').value;
  CFG.routing.subagents.interceptCloudCodeSubagents = document.getElementById('interceptCloudCodeSubagents').checked;
  CFG.routing.subagents.injectInvokeSubagentBridge = document.getElementById('injectInvokeSubagentBridge').checked;
  CFG.routing.subagents.perMode = {};
  for (const mode of MODES) {
    const mEl = document.querySelector(`[data-mode-model="${mode}"]`);
    const eEl = document.querySelector(`[data-mode-effort="${mode}"]`);
    const m = mEl ? mEl.value : '';
    const e = eEl ? eEl.value : '';
    if (m || e) CFG.routing.subagents.perMode[mode] = { model: m, effort: e };
  }
  CFG.antigravity.unlockOrchestrator = document.getElementById('unlockOrchestrator').checked;
  CFG.routing.promptCacheControl = document.getElementById('promptCacheControl').checked;
  CFG.routing.fallbackEnabled = document.getElementById('fallbackEnabled').checked;
}

async function saveConfig(successMsg) {
  try {
    collectFormIntoConfig();
    const path = isSidecarEnv() ? '/config' : '/config?sync=1';
    const { ok, status, data } = await apiJson(path, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(CFG)
    });
    if (!ok) {
      const msg = data.error || ('HTTP ' + status);
      showError('Save failed: ' + msg);
      toast('Save failed: ' + msg);
      return false;
    }
    clearError();
    if (data.config) CFG = ensureConfigShape(data.config);
    CFG_LOADED = true;
    markDirty(false);
    renderProviders();
    renderSubagents();
    toast(successMsg || 'Saved & synced to Antigravity!');
    refreshOverview().catch(() => {});
    return true;
  } catch (err) {
    const msg = err?.message || String(err);
    showError('Save failed: ' + msg);
    toast('Save failed: ' + msg);
    return false;
  }
}

async function syncAntigravity() {
  try {
    const { ok, status, data } = await apiJson('/antigravity/sync', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}'
    });
    toast(ok ? 'Antigravity integration synced' : ('Sync error: ' + (data.error || status)));
  } catch (err) {
    toast('Sync error: ' + (err?.message || err));
  }
}

async function testProvider(pi) {
  try {
    const p = CFG.providers[pi];
    toast('Testing ' + p.id + '...');
    const { ok, status, data } = await apiJson('/providers/test', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ providerId: p.id })
    });
    toast(ok && data.ok
      ? `OK (${data.latencyMs} ms, ${data.modelCount || 0} models)`
      : ('Test failed: ' + (data.error || ('HTTP ' + status))));
  } catch (err) {
    toast('Test failed: ' + (err?.message || err));
  }
}

async function discoverModels(pi) {
  try {
    const p = CFG.providers[pi];
    toast('Fetching models from ' + p.id + '...');
    const { ok, status, data } = await apiJson('/providers/models', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ providerId: p.id })
    });
    if (!ok || !Array.isArray(data.models)) {
      toast('Fetch failed: ' + (data.error || ('HTTP ' + status)));
      return;
    }
    const existing = new Set((p.models || []).map(m => m.id));
    let added = 0;
    for (const mid of data.models.slice(0, 30)) {
      if (!existing.has(mid)) {
        const spec = knownModelSpec(p.id, p.baseUrl, mid);
        p.models.push({
          id: mid, name: mid, alias: '', enabled: true, hidden: false,
          reasoning: spec ? spec.reasoning : false,
          supportsTools: true,
          supportsImages: spec ? spec.supportsImages : false,
          supportsVideo: false,
          contextWindow: spec ? spec.contextWindow : 128000,
          maxOutputTokens: spec ? spec.maxOutputTokens : 16384,
          defaultMaxOutput: spec ? spec.defaultMaxOutput : 16384,
          roles: [],
          thinking: spec ? spec.thinking : { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
        });
        added++;
      }
    }
    renderProviders();
    renderSubagents();
    if (added > 0) {
      await saveConfig(`Discovered ${data.models.length} models (added ${added} & saved)`);
    } else {
      toast(`Discovered ${data.models.length} models (all already configured)`);
    }
  } catch (err) {
    toast('Fetch failed: ' + (err?.message || err));
  }
}


let MONITOR_CHAT = '';
let MONITOR_CHAT_OPTIONS_SIG = '';
let MONITOR_REQ_SEQ = 0;
let latestMonitorData = null;

const SPEND_PRICE_KEY = 'agycm.monitor.spendPrices.v1';
function loadSpendPrices() {
  try {
    const raw = JSON.parse(localStorage.getItem(SPEND_PRICE_KEY) || '{}');
    return {
      inPerM: Math.max(0, Number(raw.inPerM || 0)),
      outPerM: Math.max(0, Number(raw.outPerM || 0)),
      reasonPerM: Math.max(0, Number(raw.reasonPerM || 0)),
      cachePerM: Math.max(0, Number(raw.cachePerM || 0)),
      image: Math.max(0, Number(raw.image || 0)),
      fxUsdEur: Math.max(0, Number(raw.fxUsdEur || 0)) || 0.935605,
      vatPct: Math.max(0, Number(raw.vatPct || 0)),
      fxManual: !!raw.fxManual,
    };
  } catch { return { inPerM: 0, outPerM: 0, reasonPerM: 0, cachePerM: 0, image: 0, fxUsdEur: 0.935605, vatPct: 0, fxManual: false }; }
}
function saveSpendPrices(p) { try { localStorage.setItem(SPEND_PRICE_KEY, JSON.stringify(p)); } catch {} }
function applySpendPricesToInputs() {
  const p = loadSpendPrices();
  const set = (id, v) => { const el = document.getElementById(id); if (el) el.value = String(v); };
  set('priceInPerM', p.inPerM); set('priceOutPerM', p.outPerM); set('priceReasonPerM', p.reasonPerM);
  set('priceCachePerM', p.cachePerM); set('priceImage', p.image); set('priceFxUsdEur', p.fxUsdEur);
  set('priceVatPct', p.vatPct);
}
function readSpendPricesFromInputs() {
  const num = (id) => { const el = document.getElementById(id); const v = Number(el && el.value); return Number.isFinite(v) && v >= 0 ? v : 0; };
  const prev = loadSpendPrices();
  const fx = num('priceFxUsdEur') || 0.935605;
  return { inPerM: num('priceInPerM'), outPerM: num('priceOutPerM'), reasonPerM: num('priceReasonPerM'), cachePerM: num('priceCachePerM'), image: num('priceImage'), fxUsdEur: fx, vatPct: num('priceVatPct'), fxManual: prev.fxManual || fx !== prev.fxUsdEur };
}
let lastKoiPricingModel = '';
let lastKoiPricingAt = 0;
async function refreshFxRateAuto() {
  const p = loadSpendPrices();
  if (p.fxManual) return;
  try {
    const r = await fetch('https://open.er-api.com/v6/latest/USD', { headers: { 'Accept': 'application/json' } });
    if (!r.ok) return;
    const j = await r.json();
    const eur = Number((j && j.rates && j.rates.EUR) || 0);
    if (!eur || !Number.isFinite(eur)) return;
    const cur = loadSpendPrices();
    if (cur.fxManual) return;
    cur.fxUsdEur = eur;
    saveSpendPrices(cur);
    applySpendPricesToInputs();
    const src = document.getElementById('monitorSpendSource');
    if (src && /waiting/i.test(String(src.textContent||''))) src.textContent = `FX auto: 1 USD = ${eur} EUR (open.er-api.com)`;
    if (latestMonitorData) renderMonitorSpend(latestMonitorData);
  } catch {}
}
async function maybeAutoPriceFromKoi(data) {
  try {
    const chat = data && data.chat;
    const provider = String((chat && (chat.workingProvider || chat.workingProviderName)) || '').toLowerCase();
    const modelId = String((chat && (chat.workingModel || chat.workingTargetRef)) || '');
    if (!provider.includes('koi') && !modelId.toLowerCase().includes('deepseek/')) return;
    const now = Date.now();
    if (modelId === lastKoiPricingModel && (now - lastKoiPricingAt) < 300000) return;
    lastKoiPricingModel = modelId;
    lastKoiPricingAt = now;
    const q = modelId ? ('?model=' + encodeURIComponent(modelId)) : '';
    const r = await fetch('./api/koi-pricing' + q, { headers: { 'Accept': 'application/json' } });
    if (!r.ok) return;
    const j = await r.json();
    const p = j && j.pricing;
    if (!p) return;
    // Koi returns USD per 1M tokens. Show as EUR fields by applying FX input.
    const fxEl = document.getElementById('priceFxUsdEur');
    const fx = Math.max(0, Number(fxEl && fxEl.value)) || 1.0;
    const set = (id, v) => { const el = document.getElementById(id); if (el) el.value = String((Number(v||0) * fx).toFixed(6)); };
    set('priceInPerM', p.input_usd);
    set('priceOutPerM', p.output_usd);
    // reasoning not priced separately; cached input maps to cache-read
    set('priceCachePerM', p.cached_input_usd);
    // keep image/reasoning manual unless known
    const src = document.getElementById('monitorSpendSource');
    if (src) src.textContent = `Auto-priced from Koi (${j.matchedModel || modelId || 'model'}) USD/1M: in=${p.input_usd} out=${p.output_usd} cached=${p.cached_input_usd} · FX USD→EUR=${fx}`;
    saveSpendPrices(readSpendPricesFromInputs());
    if (latestMonitorData) renderMonitorSpend(latestMonitorData);
  } catch {}
}
function onSpendPriceChange() { saveSpendPrices(readSpendPricesFromInputs()); if (latestMonitorData) renderMonitorSpend(latestMonitorData); }
function fmtEur(v) {
  if (v === null || v === undefined || !Number.isFinite(v)) return 'N/A';
  const a = Math.abs(v);
  if (a === 0) return '€0.00';
  if (a < 0.0001) return '€' + v.toExponential(2);
  if (a < 0.01) return '€' + v.toFixed(6);
  if (a < 1) return '€' + v.toFixed(4);
  if (a < 1000) return '€' + v.toFixed(2);
  return '€' + v.toLocaleString(undefined, {maximumFractionDigits: 0});
}
function renderMonitorPeaks(data) {
  const el = document.getElementById('monitorPeakStats');
  if (!el) return;
  const s = (data && data.all) || {};
  const rows = [
    ['Peak 1m', s.peakRecentTokensPerSec1m],
    ['Peak 5m', s.peakRecentTokensPerSec5m],
    ['Peak 15m', s.peakRecentTokensPerSec15m],
    ['Peak 1h', s.peakRecentTokensPerSec1h],
    ['Peak 8h', s.peakRecentTokensPerSec8h],
    ['Peak 24h', s.peakRecentTokensPerSec24h],
    ['Peak 7d', s.peakRecentTokensPerSec7d],
    ['Peak 30d', s.peakRecentTokensPerSec30d],
    ['Peak all-time', s.peakRecentTokensPerSecAllTime],
  ];
  el.innerHTML = rows.map(([label, v]) => statTile(label, fmtRate(v), 'Max recent 60s output tok/s observed')).join('');
}

function renderMonitorSpend(data) {
  const el = document.getElementById('monitorSpendStats');
  if (!el) return;
  const p = readSpendPricesFromInputs();
  const s = (data && data.all) || {};
  const uptime = Math.max(1, Number(data && data.uptimeSec || 0));
  const inTok = Number(s.inputTokens || 0);
  const outTok = Number(s.outputTokens || 0);
  const reasonTok = Number(s.reasoningTokens || 0);
  const cacheTok = Number(s.cacheReadTokens || 0);
  const images = Number(s.imagesTotal || 0);
  const priced = (p.inPerM + p.outPerM + p.reasonPerM + p.cachePerM + p.image) > 0;
  const totalNet = (inTok/1e6)*p.inPerM + (outTok/1e6)*p.outPerM + (reasonTok/1e6)*p.reasonPerM + (cacheTok/1e6)*p.cachePerM + images*p.image;
  const vatRate = Math.max(0, Number(p.vatPct || 0)) / 100;
  const perSecNet = priced ? (totalNet / uptime) : null;
  const windows = [
    ['EUR / second', 1],
    ['EUR / minute', 60],
    ['EUR / hour', 3600],
    ['EUR / 8 hours', 8*3600],
    ['EUR / 24 hours', 24*3600],
    ['EUR / week', 7*24*3600],
    ['EUR / month (30d)', 30*24*3600],
    ['EUR / 3 months', 90*24*3600],
    ['EUR / half year', 182*24*3600],
    ['EUR / year', 365*24*3600],
    ['EUR / 6 years', 6*365*24*3600],
    ['EUR / 18 years', 18*365*24*3600],
    ['EUR / 100 years', 100*365*24*3600],
  ];
  const fmtWindow = (secs) => {
    if (!priced) return { gross: 'N/A', hint: 'Set a price above to compute rates.' };
    const net = perSecNet * secs;
    const vat = net * vatRate;
    const gross = net + vat;
    return { gross: fmtEur(gross), hint: `net ${fmtEur(net)} + VAT ${fmtEur(vat)} (${(vatRate*100).toFixed(2)}%)` };
  };
  el.innerHTML = windows.map(([label, secs]) => { const w = fmtWindow(secs); return statTile(label, w.gross, w.hint); }).join('')
    + statTile('Total so far (net)', priced ? fmtEur(totalNet) : 'N/A', `in=${inTok} out=${outTok} reason=${reasonTok} cache=${cacheTok} images=${images}`)
    + statTile('Total so far (VAT)', priced ? fmtEur(totalNet * vatRate) : 'N/A', `VAT ${(vatRate*100).toFixed(2)}%`)
    + statTile('Total so far (gross)', priced ? fmtEur(totalNet * (1 + vatRate)) : 'N/A', 'net + VAT');
}

function renderMonitorPeaks(data) {
  const el = document.getElementById('monitorPeakStats');
  if (!el) return;
  const s = (data && data.all) || {};
  const rows = [
    ['Peak 1m', s.peakRecentTokensPerSec1m],
    ['Peak 5m', s.peakRecentTokensPerSec5m],
    ['Peak 15m', s.peakRecentTokensPerSec15m],
    ['Peak 1h', s.peakRecentTokensPerSec1h],
    ['Peak 8h', s.peakRecentTokensPerSec8h],
    ['Peak 24h', s.peakRecentTokensPerSec24h],
    ['Peak 7d', s.peakRecentTokensPerSec7d],
    ['Peak 30d', s.peakRecentTokensPerSec30d],
    ['Peak all-time', s.peakRecentTokensPerSecAllTime],
  ];
  el.innerHTML = rows.map(([label, v]) => statTile(label, fmtRate(v), 'Max recent 60s output tok/s observed')).join('');
}

function renderMonitorSpend(data) {
  const el = document.getElementById('monitorSpendStats');
  if (!el) return;
  const p = readSpendPricesFromInputs();
  const s = (data && data.all) || {};
  const uptime = Math.max(1, Number(data && data.uptimeSec || 0));
  const inTok = Number(s.inputTokens || 0);
  const outTok = Number(s.outputTokens || 0);
  const reasonTok = Number(s.reasoningTokens || 0);
  const cacheTok = Number(s.cacheReadTokens || 0);
  const images = Number(s.imagesTotal || 0);
  const priced = (p.inPerM + p.outPerM + p.reasonPerM + p.cachePerM + p.image) > 0;
  const totalEur = (inTok/1e6)*p.inPerM + (outTok/1e6)*p.outPerM + (reasonTok/1e6)*p.reasonPerM + (cacheTok/1e6)*p.cachePerM + images*p.image;
  const perSec = priced ? (totalEur / uptime) : null;
  const windows = [
    ['EUR / second', 1],
    ['EUR / minute', 60],
    ['EUR / hour', 3600],
    ['EUR / 8 hours', 8*3600],
    ['EUR / 24 hours', 24*3600],
    ['EUR / week', 7*24*3600],
    ['EUR / month (30d)', 30*24*3600],
    ['EUR / 3 months', 90*24*3600],
    ['EUR / half year', 182*24*3600],
    ['EUR / year', 365*24*3600],
    ['EUR / 6 years', 6*365*24*3600],
    ['EUR / 18 years', 18*365*24*3600],
    ['EUR / 100 years', 100*365*24*3600],
  ];
  const note = priced ? `Avg since gateway start (${Math.round(uptime)}s). Extrapolated.` : 'Set a price above to compute rates.';
  el.innerHTML = windows.map(([label, secs]) => statTile(label, priced ? fmtEur(perSec * secs) : 'N/A', note)).join('')
    + statTile('Total so far (priced)', priced ? fmtEur(totalEur) : 'N/A', `in=${inTok} out=${outTok} reason=${reasonTok} cache=${cacheTok} images=${images}`);
}

function fmtRate(v) {
  const n = Number(v);
  if (!Number.isFinite(n) || n <= 0) return '0.0';
  return n >= 100 ? n.toFixed(0) : n.toFixed(1);
}

function fmtMs(v) {
  const n = Number(v);
  if (!Number.isFinite(n) || n <= 0) return '-';
  return n >= 1000 ? (n / 1000).toFixed(2) + ' s' : Math.round(n) + ' ms';
}

function fmtClock(ms) {
  const n = Number(ms);
  if (!Number.isFinite(n) || n <= 0) return '-';
  try { return new Date(n).toLocaleTimeString(); } catch { return '-'; }
}

function statTile(label, value, hint) {
  return `<div class="stat"><div class="stat-label">${esc(label)}</div><div class="stat-value">${esc(value)}</div>${hint ? `<div class="stat-hint">${esc(hint)}</div>` : ''}</div>`;
}

function renderMonitorStats(el, s, scope) {
  if (!el) return;
  if (!s) { el.innerHTML = ''; return; }
  const all = scope === 'all';
  el.innerHTML = [
    statTile(all ? 'Current tok/s (all streams)' : 'Current tok/s (this chat)', fmtRate(s.tokensPerSec), 'Live aggregate output rate'),
    statTile('Recent tok/s (60s)', fmtRate(s.recentTokensPerSec), 'Completed output / window'),
    statTile(all ? 'Avg TTFT (all chats)' : 'Avg TTFT (this chat)', fmtMs(s.ttftAvgMs), 'Session average'),
    statTile('Avg TTFT (60s)', fmtMs(s.ttftAvg60sMs), `${Number(s.ttftCount60s || 0)} samples`),
    statTile('Max TTFT (60s)', fmtMs(s.ttftMax60sMs), 'Largest TTFT in last 60s'),
    statTile('Max TTFT (all-time)', fmtMs(s.ttftMaxMs), 'Largest TTFT since gateway start'),
    statTile(all ? 'Images/min sent (all chats)' : 'Images/min sent (this chat)', fmtRate(s.imagesPerMin), `${Number(s.imagesLast60s || 0)} in last 60s · ${Number(s.imagesTotal || 0)} total`),
    statTile('Active requests', String(Number(s.active || 0)), `${fmtRate(s.requestsPerMin)} req/min`),
    statTile('Requests (session)', String(Number(s.requestsTotal || 0)), `${Number(s.requestsOk || 0)} ok · ${Number(s.requestsFailed || 0)} failed`),
    statTile('Output / reasoning tokens', `${formatTokens(s.outputTokens)} / ${formatTokens(s.reasoningTokens)}`, `Cache read ${formatTokens(s.cacheReadTokens)}`),
  ].join('');
}

function renderMonitorInfo(chat) {
  const el = document.getElementById('monitorChatInfo');
  if (!el) return;
  if (!chat) {
    el.innerHTML = '<span class="muted">No custom-model traffic yet.</span>';
    return;
  }
  const selected = chat.selectedModel || '-';
  const workingRef = chat.workingTargetRef || '-';
  const modelId = chat.workingModel || '-';
  const modelName = chat.workingModelName || '';
  const provider = chat.workingProvider || '-';
  const providerName = chat.workingProviderName || '';
  const mismatch = !!chat.workingModel && selected !== '-' && selected !== chat.workingModel && selected !== workingRef;
  const activeRows = (chat.activeTargets || []).map(t => {
    const label = `${t.requestedModel || '-'} -> ${t.targetRef || '-'} (${t.providerName || t.providerId || '-'}) · ${t.routeReason || '-'}`;
    const extra = Number(t.estimatedTokens || 0) > 0 ? ` · ~${formatTokens(t.estimatedTokens)} tok` : '';
    return `<div class="muted" style="margin-top:4px">Active: ${esc(label)} · ${Number(t.ageMs || 0)} ms${esc(extra)}</div>`;
  }).join('');
  el.innerHTML = `<div class="monitor-info">
    <div class="monitor-info-item"><div class="stat-label">Chat scope</div><code>${esc(chat.id)}</code></div>
    <div class="monitor-info-item"><div class="stat-label">Selected model (Antigravity picker)</div><code>${esc(selected)}</code></div>
    <div class="monitor-info-item"><div class="stat-label">Working model now ${mismatch ? '<span class="badge warn">different from selected</span>' : ''}</div><strong>${esc(modelName || modelId)}</strong>${modelName && modelId !== '-' && modelName !== modelId ? ` <code>${esc(modelId)}</code>` : ''}<div class="muted">target: <code>${esc(workingRef)}</code></div></div>
    <div class="monitor-info-item"><div class="stat-label">Working provider</div><strong>${esc(providerName || provider)}</strong>${providerName && provider !== '-' ? ` <code>${esc(provider)}</code>` : ''}</div>
    <div class="monitor-info-item"><div class="stat-label">Route reason</div><code>${esc(chat.routeReason || '-')}</code></div>
  </div>${activeRows}`;
}

function renderMonitorReasoning(chat) {
  const pre = document.getElementById('monitorReasoning');
  const meta = document.getElementById('monitorReasoningMeta');
  if (!pre || !meta) return;
  const text = (chat && chat.reasoningText) ? chat.reasoningText : '';
  const atBottom = pre.scrollHeight - pre.scrollTop - pre.clientHeight < 40;
  pre.textContent = text || 'No reasoning captured yet for this chat.';
  if (text && atBottom) pre.scrollTop = pre.scrollHeight;
  if (!chat) {
    meta.textContent = '';
    return;
  }
  const state = chat.reasoningActive
    ? '<span class="badge accent">STREAMING</span>'
    : (text ? '<span class="badge">buffered</span>' : '<span class="badge">idle</span>');
  meta.innerHTML = `${state} <span class="muted">${esc(chat.id)} · ${Number(chat.reasoningBytes || 0)} bytes captured · updated ${esc(fmtClock(chat.reasoningUpdatedMs))}</span>`;
}

function renderMonitorChatOptions(data) {
  const sel = document.getElementById('monitorChatSelect');
  if (!sel) return;
  const chats = data.chats || [];
  const latest = chats.length ? chats[0].id : '';
  const entries = [{
    value: '',
    label: 'Auto - latest active chat' + (latest ? ` (${latest})` : ''),
  }];
  for (const c of chats) {
    const model = c.workingModel || c.workingTargetRef || 'not routed yet';
    const provider = c.workingProvider ? ` @ ${c.workingProvider}` : '';
    entries.push({
      value: c.id,
      label: `${c.id} · ${c.selectedModel || '?'} -> ${model}${provider}${c.active ? ' · active' : ''}`,
    });
  }
  const sig = JSON.stringify(entries);
  if (sig !== MONITOR_CHAT_OPTIONS_SIG) {
    MONITOR_CHAT_OPTIONS_SIG = sig;
    sel.innerHTML = entries.map(e => `<option value="${esc(e.value)}">${esc(e.label)}</option>`).join('');
  }
  if (MONITOR_CHAT && !chats.some(c => c.id === MONITOR_CHAT)) MONITOR_CHAT = '';
  sel.value = MONITOR_CHAT;
}

function onMonitorChatChange() {
  const sel = document.getElementById('monitorChatSelect');
  MONITOR_CHAT = sel ? sel.value : '';
  refreshMonitor().catch(() => {});
}

async function refreshMonitor() {
  const badge = document.getElementById('monitorStatusBadge');
  if (!badge) return;
  const seq = ++MONITOR_REQ_SEQ;
  const requestedChat = MONITOR_CHAT;
  const q = requestedChat ? `?chat=${encodeURIComponent(requestedChat)}` : '';
  let res;
  try {
    res = await apiJson('/monitor' + q);
  } catch (err) {
    if (seq === MONITOR_REQ_SEQ) {
      badge.textContent = 'Monitor offline';
      badge.className = 'badge danger';
    }
    return;
  }
  if (seq !== MONITOR_REQ_SEQ) return;
  const { ok, data } = res || {};
  if (!ok || !data || data.ok === false) {
    badge.textContent = 'Monitor offline';
    badge.className = 'badge danger';
    return;
  }
  if (requestedChat && data.selectedChatId && data.selectedChatId !== requestedChat) MONITOR_CHAT = '';
  latestMonitorData = data;
  renderMonitorChatOptions(data);
  badge.textContent = `Live · ${fmtClock(data.generatedAtMs)}`;
  badge.className = 'badge ok';
  renderMonitorStats(document.getElementById('monitorAllStats'), data.all, 'all');
  renderMonitorSpend(data);
  renderMonitorPeaks(data);
  maybeAutoPriceFromKoi(data);
  const chat = data.chat || null;
  renderMonitorInfo(chat);
  renderMonitorStats(document.getElementById('monitorChatStats'), chat, 'chat');
  renderMonitorReasoning(chat);
}

async function resetMetrics() {
  try {
    await apiJson('/metrics/reset', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' });
    MONITOR_CHAT = '';
    MONITOR_CHAT_OPTIONS_SIG = '';
    await refreshOverview();
    await refreshMonitor();
  } catch (err) {
    toast('Reset failed: ' + (err?.message || err));
  }
}

async function resetFailover() {
  try {
    await apiJson('/failover/reset', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' });
    toast('Cleared provider breakers & balance failover');
    await refreshOverview();
  } catch (err) {
    toast('Failover reset failed: ' + (err?.message || err));
  }
}

async function refreshOverview() {
  const { ok, status, data: ov } = await apiJson('/overview');
  const b = document.getElementById('healthBadge');
  if (!ok) {
    b.textContent = 'Offline';
    b.className = 'badge danger';
    throw new Error(ov.error || ('HTTP ' + status));
  }
  const srpm = ov.subagentRpm || {};
  const rpmTag = typeof srpm.last1m === 'number' ? ` · ${srpm.last1m.toFixed(1)} sub/min` : '';
  b.textContent = `Online · ${ov.uptimeSec}s${rpmTag}`;
  b.className = 'badge ok';
  const passCount = typeof ov.passthroughRequests === 'number' ? ` · Native passthrough: <strong>${ov.passthroughRequests}</strong>` : '';
  document.getElementById('statusSummary').innerHTML =
    `Endpoint: <code>${esc(ov.endpoint)}</code> · Custom requests: <strong>${ov.totalRequests}</strong> · Subagent requests: <strong>${ov.subagentRequests}</strong>${passCount} · Force-all subagents: <strong>${ov.forceAllSubagents ? 'ON' : 'OFF'}</strong>`;
  const rpmEl = document.getElementById('rpmSummary');
  if (rpmEl && typeof srpm.last1m === 'number') {
    const provs = ov.providerStats || {};
    const provText = Object.entries(provs).map(([pid, st]) =>
      `<code>${esc(pid)}</code>: ${st.totalCount} (${Number(st.last1m || 0).toFixed(1)}/m)`).join(' · ');
    const queues = ov.providerQueues || {};
    const qText = Object.entries(queues).map(([pid, q]) =>
      `<code>${esc(pid)}</code> ${q.windowCount}/${q.maxRpm} RPM (queued: <strong>${q.queued}</strong>, waits: ${q.totalWaits})`).join(' · ');
    rpmEl.innerHTML =
      `Subagent API avg req/min: 1m <strong>${srpm.last1m.toFixed(2)}</strong> (${srpm.last1mCount || 0}) · 5m <strong>${Number(srpm.last5m || 0).toFixed(2)}</strong> · 15m <strong>${Number(srpm.last15m || 0).toFixed(2)}</strong> · Session avg <strong>${Number(srpm.sessionAvg || 0).toFixed(2)}</strong>` +
      (provText ? `<br/>Providers served: ${provText}` : '') +
      (qText ? `<br/>Pacing queues: ${qText}` : '');
  }
  const foEl = document.getElementById('failoverSummary');
  if (foEl) {
    const bf = ov.balanceFailover || {};
    if (bf.active) {
      const items = (bf.exhaustedProviders || []).map(x =>
        `<code>${esc(x.providerId)}</code> &rarr; <code>${esc(x.switchedToRef || 'fallback')}</code>`).join(', ');
      foEl.innerHTML = `<span class="badge danger">Balance Failover ACTIVE</span> Switched directly: ${items} (${bf.failoverRequests || 0} failover reqs)`;
    } else {
      foEl.innerHTML = `<span class="badge ok">Balance Failover Standby</span> Automatic switch active if primary balance is insufficient.`;
    }
  }
  const body = document.getElementById('recentBody');
  body.innerHTML = '';
  const recent = (ov.recent || []).slice().reverse();
  if (recent.length === 0) {
    body.innerHTML = '<tr><td colspan="6" class="muted">No custom-model requests yet.</td></tr>';
  } else {
    for (const ev of recent) {
      const tr = document.createElement('tr');
      tr.innerHTML = `<td><code>${esc(ev.targetRef)}</code></td><td>${esc(ev.routeReason)}</td><td>${esc(ev.subagentMode || '-')}</td><td>${esc(ev.status)}</td><td>${ev.inputTokens}/${ev.outputTokens}</td><td>${ev.latencyMs} ms</td>`;
      body.appendChild(tr);
    }
  }
}

async function refreshAll() {
  try {
    const [cfgRes, prRes] = await Promise.all([apiJson('/config'), apiJson('/presets')]);
    if (!cfgRes.ok) throw new Error('config: ' + (cfgRes.data.error || ('HTTP ' + cfgRes.status)));
    if (!prRes.ok) throw new Error('presets: ' + (prRes.data.error || ('HTTP ' + prRes.status)));
    CFG = ensureConfigShape(cfgRes.data);
    CFG_LOADED = true;
    PRESETS = prRes.data.presets || [];
    const ps = document.getElementById('presetSelect');
    ps.innerHTML = '<option value="">-- Choose a preset --</option>';
    for (const p of PRESETS) {
      const o = document.createElement('option');
      o.value = p.id;
      o.textContent = p.name;
      ps.appendChild(o);
    }
    markDirty(false);
    renderProviders();
    renderSubagents();
    await refreshOverview();
    await refreshMonitor();
    clearError();
  } catch (err) {
    const b = document.getElementById('healthBadge');
    b.textContent = 'Offline';
    b.className = 'badge danger';
    const msg = 'Gateway unreachable: ' + (err?.message || err);
    showError(msg);
    toast(msg);
  }
}

renderProviders();
renderSubagents();
applySpendPricesToInputs();
refreshFxRateAuto();
refreshAll();
document.addEventListener('visibilitychange', () => {
  if (!document.hidden && !DIRTY) refreshAll();
});
window.addEventListener('focus', () => {
  if (!DIRTY) refreshAll();
});
setInterval(() => {
  if (!document.hidden && CFG_LOADED) {
    if (!DIRTY) refreshAll();
    else refreshOverview().catch(() => {});
  }
}, 10000);
setInterval(() => {
  if (!document.hidden && CFG_LOADED) refreshMonitor().catch(() => {});
}, 2000);
</script>
</body>
</html>
)HTML";

}  // namespace agycm

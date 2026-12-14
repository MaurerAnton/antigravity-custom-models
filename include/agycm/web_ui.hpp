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
<style>
  :root {
    --bg: var(--background, #0f1117);
    --surface: var(--card, #171a23);
    --surface-2: var(--secondary, #1f2430);
    --border: var(--border-color, #2c3345);
    --text: var(--foreground, #e6eaf2);
    --muted: var(--muted-foreground, #939db4);
    --accent: #5b8cff;
    --accent-hover: #4778f5;
    --ok: #38c172;
    --warn: #f59e0b;
    --danger: #ef4444;
    --radius: 10px;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 16px;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Inter, sans-serif;
    font-size: 13px; color: var(--text); background: var(--bg);
    line-height: 1.45;
  }
  header {
    display: flex; align-items: center; justify-content: space-between;
    gap: 12px; margin-bottom: 16px; padding-bottom: 12px;
    border-bottom: 1px solid var(--border);
  }
  h1 { font-size: 16px; margin: 0; display: flex; align-items: center; gap: 8px; }
  .badge {
    font-size: 11px; padding: 2px 8px; border-radius: 999px;
    background: var(--surface-2); border: 1px solid var(--border); color: var(--muted);
  }
  .badge.ok { color: var(--ok); border-color: rgba(56,193,114,.35); background: rgba(56,193,114,.1); }
  .badge.accent { color: var(--accent); border-color: rgba(91,140,255,.35); background: rgba(91,140,255,.12); }
  .card {
    background: var(--surface); border: 1px solid var(--border);
    border-radius: var(--radius); padding: 14px; margin-bottom: 14px;
  }
  .card.highlight {
    border-color: rgba(91,140,255,.55);
    box-shadow: 0 0 0 1px rgba(91,140,255,.2) inset;
  }
  .card h2 { font-size: 14px; margin: 0 0 8px 0; display: flex; align-items: center; justify-content: space-between; }
  .muted { color: var(--muted); font-size: 12px; }
  .row { display: flex; gap: 10px; flex-wrap: wrap; align-items: center; margin-top: 8px; }
  .grid2 { display: grid; grid-template-columns: repeat(auto-fit, minmax(220px, 1fr)); gap: 10px; margin-top: 8px; }
  label { display: flex; flex-direction: column; gap: 4px; font-size: 12px; color: var(--muted); }
  label.inline { flex-direction: row; align-items: center; gap: 8px; color: var(--text); font-size: 13px; cursor: pointer; }
  input[type=text], input[type=password], input[type=number], select {
    background: var(--surface-2); color: var(--text);
    border: 1px solid var(--border); border-radius: 6px;
    padding: 7px 9px; font-size: 13px; width: 100%;
  }
  input[type=checkbox] { width: 16px; height: 16px; accent-color: var(--accent); cursor: pointer; }
  button {
    background: var(--surface-2); color: var(--text);
    border: 1px solid var(--border); border-radius: 6px;
    padding: 7px 12px; font-size: 12px; font-weight: 600; cursor: pointer;
  }
  button:hover { border-color: var(--accent); }
  button.primary { background: var(--accent); border-color: var(--accent); color: #fff; }
  button.primary:hover { background: var(--accent-hover); }
  button.danger { color: var(--danger); border-color: rgba(239,68,68,.4); }
  table { width: 100%; border-collapse: collapse; margin-top: 8px; font-size: 12px; }
  th, td { text-align: left; padding: 6px 8px; border-bottom: 1px solid var(--border); }
  th { color: var(--muted); font-weight: 600; }
  .provider-box {
    background: var(--surface-2); border: 1px solid var(--border);
    border-radius: 8px; padding: 10px; margin-top: 10px;
  }
  .toast {
    position: fixed; bottom: 16px; right: 16px; padding: 10px 14px;
    border-radius: 8px; background: #1e293b; border: 1px solid var(--accent);
    color: var(--text); display: none; z-index: 99; max-width: 360px;
  }
  .tabs { display: flex; gap: 6px; margin-bottom: 14px; }
  .tab { padding: 6px 12px; border-radius: 6px; background: var(--surface); border: 1px solid var(--border); cursor: pointer; }
  .tab.active { background: var(--accent); border-color: var(--accent); color: #fff; }
  .hidden { display: none; }
</style>
</head>
<body>
<header>
  <h1>Antigravity Custom Models <span class="badge accent">C++26</span> <span id="healthBadge" class="badge">Connecting...</span></h1>
  <div class="row" style="margin:0">
    <button onclick="syncAntigravity()">Sync Antigravity</button>
    <button class="primary" onclick="saveConfig()">Save &amp; Apply</button>
  </div>
</header>

<div class="tabs">
  <button class="tab active" data-tab="subagents" onclick="switchTab('subagents')">Subagents</button>
  <button class="tab" data-tab="providers" onclick="switchTab('providers')">Providers &amp; Models</button>
  <button class="tab" data-tab="activity" onclick="switchTab('activity')">Activity &amp; Status</button>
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
      <input type="checkbox" id="forceAllSubagents" onchange="updateSubagentBadge()" />
      <strong>Route ALL subagents to custom model</strong>
    </label>
    <div class="grid2">
      <label>
        Default Subagent Custom Model
        <select id="defaultSubagentModel"></select>
      </label>
      <label>
        Default Subagent Effort
        <select id="defaultSubagentEffort">
          <option value="">Model default</option>
          <option value="off">Off</option>
          <option value="minimal">Minimal</option>
          <option value="low">Low</option>
          <option value="medium">Medium</option>
          <option value="high">High</option>
          <option value="max">Max</option>
        </select>
      </label>
    </div>
    <div class="row" style="margin-top:12px">
      <label class="inline">
        <input type="checkbox" id="interceptCloudCodeSubagents" />
        Intercept subagents from native CloudCode parent models
      </label>
      <label class="inline">
        <input type="checkbox" id="injectInvokeSubagentBridge" />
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
        <select id="presetSelect" onchange="applyPreset()"></select>
      </label>
      <label>
        Provider ID
        <input type="text" id="newProvId" placeholder="e.g. openrouter" />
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
        <input type="text" id="newModelId" placeholder="e.g. claude-sonnet-4-5 or gpt-5" />
      </label>
      <label>
        Display Name
        <input type="text" id="newModelName" placeholder="Optional label in picker" />
      </label>
    </div>
    <div class="row">
      <label class="inline"><input type="checkbox" id="newModelReasoning" /> Reasoning / Thinking</label>
      <label class="inline"><input type="checkbox" id="newModelImages" /> Vision (Images)</label>
      <button class="primary" onclick="addProvider()">+ Add Provider &amp; Model</button>
    </div>
  </div>

  <div class="card">
    <h2>Configured Providers &amp; Models</h2>
    <div id="providersList"></div>
  </div>

  <div class="card">
    <h2>Antigravity Integration Options</h2>
    <div class="row">
      <label class="inline"><input type="checkbox" id="unlockOrchestrator" /> Unlock Orchestrator mode with custom models</label>
      <label class="inline"><input type="checkbox" id="promptCacheControl" /> Enable Anthropic prompt cache breakpoints</label>
      <label class="inline"><input type="checkbox" id="fallbackEnabled" /> Enable fallback chain</label>
    </div>
  </div>
</section>

<!-- TAB 3: ACTIVITY & STATUS -->
<section id="tab-activity" class="hidden">
  <div class="card">
    <h2>Gateway Status <button onclick="refreshAll()">Refresh</button></h2>
    <div id="statusSummary" class="muted">Loading...</div>
  </div>
  <div class="card">
    <h2>Recent Requests <button onclick="resetMetrics()">Reset Stats</button></h2>
    <table>
      <thead>
        <tr><th>Target Model</th><th>Route</th><th>Subagent</th><th>Status</th><th>Tokens (In/Out)</th><th>Latency</th></tr>
      </thead>
      <tbody id="recentBody"></tbody>
    </table>
  </div>
</section>

<div id="toast" class="toast"></div>

<script>
const MODES = ['research','browser','self','swarm','run-workflow','boost','teamwork','find-skills','image-generator'];
let CFG = null;
let PRESETS = [];

// Works both inside Antigravity Sidecar (window.sidecar.fetch + /api) and standalone browser (/api/v1)
const IS_SIDECAR = !!(window.sidecar && typeof window.sidecar.fetch === 'function');
const API_PREFIX = IS_SIDECAR ? '/api' : '/api/v1';

function apiFetch(path, opts) {
  const url = API_PREFIX + path;
  if (IS_SIDECAR) return window.sidecar.fetch(url, opts);
  return window.fetch(url, opts);
}

function toast(msg) {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.style.display = 'block';
  clearTimeout(window._toastTimer);
  window._toastTimer = setTimeout(() => { el.style.display = 'none'; }, 3500);
}

function switchTab(name) {
  for (const id of ['subagents','providers','activity']) {
    document.getElementById('tab-' + id).classList.toggle('hidden', id !== name);
  }
  document.querySelectorAll('.tab').forEach(btn => btn.classList.toggle('active', btn.dataset.tab === name));
}

function allEnabledModelRefs() {
  const refs = [];
  if (!CFG || !CFG.providers) return refs;
  for (const p of CFG.providers) {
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
    tr.innerHTML = `<td><code>${mode}</code></td><td><select data-mode-model="${mode}"></select></td><td>
      <select data-mode-effort="${mode}">
        <option value="">Default</option>
        <option value="off">Off</option>
        <option value="minimal">Minimal</option>
        <option value="low">Low</option>
        <option value="medium">Medium</option>
        <option value="high">High</option>
        <option value="max">Max</option>
      </select></td>`;
    tbody.appendChild(tr);
    populateModelSelect(tr.querySelector(`[data-mode-model="${mode}"]`), entry.model || '', '(Use default subagent model)');
    tr.querySelector(`[data-mode-effort="${mode}"]`).value = entry.effort || '';
  }
}

function renderProviders() {
  const container = document.getElementById('providersList');
  container.innerHTML = '';
  if (!CFG.providers || CFG.providers.length === 0) {
    container.innerHTML = '<p class="muted">No providers configured yet. Add an OpenAI-compatible or Anthropic-compatible provider above.</p>';
    return;
  }
  CFG.providers.forEach((p, pi) => {
    const div = document.createElement('div');
    div.className = 'provider-box';
    const modelsHtml = (p.models || []).map((m, mi) => `
      <tr>
        <td><input type="checkbox" ${m.enabled ? 'checked' : ''} onchange="CFG.providers[${pi}].models[${mi}].enabled=this.checked;renderSubagents()" /></td>
        <td><strong>${m.name || m.id}</strong><br><span class="muted">${p.id}/${m.id}</span></td>
        <td>${m.reasoning ? 'Thinking' : 'Standard'}${m.supportsImages ? ' · Vision' : ''}</td>
        <td>${Math.round((m.contextWindow||200000)/1000)}k / ${Math.round((m.maxOutputTokens||16384)/1000)}k</td>
        <td><button class="danger" onclick="CFG.providers[${pi}].models.splice(${mi},1);renderProviders();renderSubagents()">Remove</button></td>
      </tr>`).join('');
    div.innerHTML = `
      <div class="row" style="margin:0;justify-content:space-between">
        <div>
          <label class="inline">
            <input type="checkbox" ${p.enabled ? 'checked' : ''} onchange="CFG.providers[${pi}].enabled=this.checked;renderSubagents()" />
            <strong>${p.name || p.id}</strong>
            <span class="badge">${p.api}</span>
            <span class="muted">${p.baseUrl}</span>
          </label>
        </div>
        <div class="row" style="margin:0">
          <button onclick="discoverModels(${pi})">Fetch Models</button>
          <button onclick="testProvider(${pi})">Test</button>
          <button onclick="toggleInlineAddModel(${pi})">+ Model</button>
          <button class="danger" onclick="CFG.providers.splice(${pi},1);renderProviders();renderSubagents()">Delete</button>
        </div>
      </div>
      <div id="add-model-row-${pi}" class="row hidden" style="margin-top:8px">
        <input type="text" id="add-model-id-${pi}" placeholder="Model ID (e.g. claude-sonnet-4-5)" style="flex:2;min-width:160px" />
        <input type="text" id="add-model-name-${pi}" placeholder="Display name (optional)" style="flex:1;min-width:120px" />
        <button class="primary" onclick="commitInlineAddModel(${pi})">Add</button>
      </div>
      <table><thead><tr><th>On</th><th>Model</th><th>Capabilities</th><th>Ctx / Out</th><th></th></tr></thead><tbody>${modelsHtml}</tbody></table>`;
    container.appendChild(div);
  });

  document.getElementById('unlockOrchestrator').checked = !!CFG.antigravity.unlockOrchestrator;
  document.getElementById('promptCacheControl').checked = CFG.routing.promptCacheControl !== false;
  document.getElementById('fallbackEnabled').checked = CFG.routing.fallbackEnabled !== false;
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
}

function addProvider() {
  const id = document.getElementById('newProvId').value.trim();
  const api = document.getElementById('newProvApi').value;
  const baseUrl = document.getElementById('newProvUrl').value.trim();
  const apiKey = document.getElementById('newProvKey').value.trim();
  const apiKeyEnv = document.getElementById('newProvKeyEnv').value.trim();
  const modelId = document.getElementById('newModelId').value.trim();
  const modelName = document.getElementById('newModelName').value.trim();
  if (!id || !baseUrl) { toast('Provider ID and Base URL are required'); return; }
  const models = [];
  if (modelId) {
    models.push({
      id: modelId, name: modelName || modelId, alias: '', enabled: true, hidden: false,
      reasoning: document.getElementById('newModelReasoning').checked,
      supportsTools: true,
      supportsImages: document.getElementById('newModelImages').checked,
      supportsVideo: false, contextWindow: 200000, maxOutputTokens: 16384, defaultMaxOutput: 16384,
      roles: [], thinking: { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
    });
  }
  const existing = CFG.providers.find(p => p.id === id);
  if (existing) {
    existing.api = api; existing.baseUrl = baseUrl;
    if (apiKey) existing.apiKey = apiKey;
    existing.apiKeyEnv = apiKeyEnv;
    if (models.length) existing.models.push(models[0]);
  } else {
    CFG.providers.push({
      id, name: id, api, baseUrl, apiKey, apiKeyEnv, enabled: true,
      preserveReasoning: false, customHeaders: {}, models
    });
  }
  document.getElementById('newProvKey').value = '';
  renderProviders();
  renderSubagents();
  toast('Provider staged — click Save & Apply to persist');
}

function toggleInlineAddModel(pi) {
  const row = document.getElementById('add-model-row-' + pi);
  if (row) row.classList.toggle('hidden');
}

function commitInlineAddModel(pi) {
  const idEl = document.getElementById('add-model-id-' + pi);
  const nameEl = document.getElementById('add-model-name-' + pi);
  const id = (idEl?.value || '').trim();
  if (!id) { toast('Enter a model ID'); return; }
  const name = (nameEl?.value || '').trim() || id;
  CFG.providers[pi].models.push({
    id, name, alias: '', enabled: true, hidden: false,
    reasoning: false, supportsTools: true, supportsImages: true, supportsVideo: false,
    contextWindow: 200000, maxOutputTokens: 16384, defaultMaxOutput: 16384,
    roles: [], thinking: { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
  });
  renderProviders();
  renderSubagents();
  toast('Model added — click Save & Apply');
}

function collectFormIntoConfig() {
  CFG.routing.subagents.forceAllSubagents = document.getElementById('forceAllSubagents').checked;
  CFG.routing.subagents.defaultModel = document.getElementById('defaultSubagentModel').value;
  CFG.routing.subagents.defaultEffort = document.getElementById('defaultSubagentEffort').value;
  CFG.routing.subagents.interceptCloudCodeSubagents = document.getElementById('interceptCloudCodeSubagents').checked;
  CFG.routing.subagents.injectInvokeSubagentBridge = document.getElementById('injectInvokeSubagentBridge').checked;
  CFG.routing.subagents.perMode = {};
  for (const mode of MODES) {
    const m = document.querySelector(`[data-mode-model="${mode}"]`).value;
    const e = document.querySelector(`[data-mode-effort="${mode}"]`).value;
    if (m || e) CFG.routing.subagents.perMode[mode] = { model: m, effort: e };
  }
  CFG.antigravity.unlockOrchestrator = document.getElementById('unlockOrchestrator').checked;
  CFG.routing.promptCacheControl = document.getElementById('promptCacheControl').checked;
  CFG.routing.fallbackEnabled = document.getElementById('fallbackEnabled').checked;
}

async function saveConfig() {
  collectFormIntoConfig();
  const res = await apiFetch(IS_SIDECAR ? '/config' : '/config?sync=1', {
    method: 'PUT', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(CFG)
  });
  const data = await res.json();
  if (!res.ok) { toast('Save failed: ' + (data.error || res.status)); return; }
  CFG = data.config || CFG;
  renderProviders();
  renderSubagents();
  toast('Saved & synced to Antigravity!');
}

async function syncAntigravity() {
  const res = await apiFetch('/antigravity/sync', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' });
  const data = await res.json();
  toast(res.ok ? 'Antigravity integration synced' : ('Sync error: ' + (data.error || res.status)));
}

async function testProvider(pi) {
  const p = CFG.providers[pi];
  toast('Testing ' + p.id + '...');
  const res = await apiFetch('/providers/test', {
    method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ providerId: p.id })
  });
  const data = await res.json();
  toast(data.ok ? `OK (${data.latencyMs} ms, ${data.modelCount || 0} models)` : ('Failed: ' + (data.error || res.status)));
}

async function discoverModels(pi) {
  const p = CFG.providers[pi];
  toast('Fetching models from ' + p.id + '...');
  const res = await apiFetch('/providers/models', {
    method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ providerId: p.id })
  });
  const data = await res.json();
  if (!res.ok || !data.models) { toast('Fetch failed: ' + (data.error || res.status)); return; }
  const existing = new Set((p.models || []).map(m => m.id));
  let added = 0;
  for (const mid of data.models.slice(0, 30)) {
    if (!existing.has(mid)) {
      p.models.push({
        id: mid, name: mid, alias: '', enabled: true, hidden: false, reasoning: false,
        supportsTools: true, supportsImages: false, supportsVideo: false,
        contextWindow: 128000, maxOutputTokens: 16384, defaultMaxOutput: 16384,
        roles: [], thinking: { mode: 'anthropic-adaptive', defaultLevel: 'high', efforts: ['low','medium','high'], budgetTokens: 0 }
      });
      added++;
    }
  }
  renderProviders();
  renderSubagents();
  toast(`Discovered ${data.models.length} models (added ${added}). Click Save & Apply.`);
}

async function resetMetrics() {
  await apiFetch('/metrics/reset', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' });
  refreshOverview();
}

async function refreshOverview() {
  const res = await apiFetch('/overview');
  if (!res.ok) return;
  const ov = await res.json();
  const b = document.getElementById('healthBadge');
  b.textContent = `Online · ${ov.uptimeSec}s`;
  b.className = 'badge ok';
  document.getElementById('statusSummary').innerHTML =
    `Endpoint: <code>${ov.endpoint}</code> · Total requests: <strong>${ov.totalRequests}</strong> · Subagent requests: <strong>${ov.subagentRequests}</strong> · Force-all subagents: <strong>${ov.forceAllSubagents ? 'ON' : 'OFF'}</strong>`;
  const body = document.getElementById('recentBody');
  body.innerHTML = '';
  for (const ev of (ov.recent || []).slice().reverse()) {
    const tr = document.createElement('tr');
    tr.innerHTML = `<td><code>${ev.targetRef}</code></td><td>${ev.routeReason}</td><td>${ev.subagentMode || '-'}</td><td>${ev.status}</td><td>${ev.inputTokens}/${ev.outputTokens}</td><td>${ev.latencyMs} ms</td>`;
    body.appendChild(tr);
  }
}

async function refreshAll() {
  const [cfgRes, prRes] = await Promise.all([apiFetch('/config'), apiFetch('/presets')]);
  CFG = await cfgRes.json();
  const prData = await prRes.json();
  PRESETS = prData.presets || [];
  const ps = document.getElementById('presetSelect');
  ps.innerHTML = '<option value="">-- Choose a preset --</option>';
  for (const p of PRESETS) {
    const o = document.createElement('option');
    o.value = p.id;
    o.textContent = p.name;
    ps.appendChild(o);
  }
  renderProviders();
  renderSubagents();
  await refreshOverview();
}

refreshAll().catch(err => toast('Gateway offline: ' + err));
</script>
</body>
</html>
)HTML";

}  // namespace agycm

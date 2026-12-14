---
name: custom-models
description: Manage custom OpenAI/Anthropic-compatible models and subagent routing in Google Antigravity via antigravity-custom-models.
---

# Antigravity Custom Models Control

Use this skill when the user wants to inspect or configure OpenAI-compatible or Anthropic-compatible models, or toggle routing of all subagents to a custom model.

## Read-only MCP Tools

- `cm_status` — Live gateway health, endpoint, request totals, and whether `forceAllSubagents` is enabled.
- `cm_models` — List configured providers and enabled custom models.
- `cm_subagent_routes` — Inspect `forceAllSubagents`, `defaultModel`, CloudCode interception state, and per-mode overrides.

## CLI Quick Reference

```bash
agy-custom-models subagents --force-all on --model openrouter/anthropic/claude-sonnet-4.5
agy-custom-models subagents --mode research --mode-model deepseek/deepseek-chat
agy-custom-models add-provider --id openrouter --api openai-compatible --base-url https://openrouter.ai/api/v1 --api-key-env OPENROUTER_API_KEY --model anthropic/claude-sonnet-4.5 --sync
agy-custom-models doctor --json
```

The interactive control panel is available inside the Antigravity Auxiliary Pane (`Custom Models`) and at `http://127.0.0.1:24190/ui`.

# SWE-bench Verified Evaluation Harness for `pico-agent`

Evaluates native `pico-agent exec` against **SWE-bench Verified** using isolated single-commit git checkouts and official `swebench.harness.run_evaluation` Docker grading.

## Prerequisites

- Built backend binary at `../../build/pico-agent` (`./scripts/build.sh`)
- Configured model endpoint in `../../config/ai.json` (with `AI_API_KEY` or provider env var set)
- Running Docker daemon (`docker info`)
- `uv` with Python 3.12

## Setup

```bash
cd evals/swebench
uv sync --python 3.12
```

## Quickstart Commands

### 1-instance canary (end-to-end check)

```bash
uv run python run_pico_swebench.py \
  --limit 1 \
  --selection stratified \
  --run-id canary_1 \
  --base-url "${AI_GATEWAY_BASE_URL}" \
  --api-key-env AI_GATEWAY_API_KEY \
  --model nvidia/nemotron-3-ultra-550b-a55b \
  --max-turns 25 \
  --timeout 240 \
  --evaluate
```

### 5-instance stratified smoke benchmark

```bash
uv run python run_pico_swebench.py \
  --limit 5 \
  --selection stratified \
  --run-id smoke_5 \
  --base-url "${AI_GATEWAY_BASE_URL}" \
  --api-key-env AI_GATEWAY_API_KEY \
  --model nvidia/nemotron-3-ultra-550b-a55b \
  --max-turns 35 \
  --timeout 360 \
  --evaluate
```

### 20-instance sample

```bash
uv run python run_pico_swebench.py \
  --limit 20 \
  --selection stratified \
  --run-id sample_20 \
  --base-url "${AI_GATEWAY_BASE_URL}" \
  --api-key-env AI_GATEWAY_API_KEY \
  --model nvidia/nemotron-3-ultra-550b-a55b \
  --max-turns 45 \
  --timeout 420 \
  --evaluate
```

### Full 500-instance SWE-bench Verified run

```bash
uv run python run_pico_swebench.py \
  --limit 500 \
  --selection first \
  --run-id verified_500 \
  --base-url "${AI_GATEWAY_BASE_URL}" \
  --api-key-env AI_GATEWAY_API_KEY \
  --model nvidia/nemotron-3-ultra-550b-a55b \
  --max-turns 50 \
  --timeout 600 \
  --evaluate \
  --eval-workers 2
```

### Resume an interrupted run

```bash
uv run python run_pico_swebench.py \
  --limit 20 \
  --selection stratified \
  --run-id sample_20 \
  --resume \
  --evaluate
```

### Evaluate specific instances

```bash
uv run python run_pico_swebench.py \
  --instance-ids "django__django-11099,sympy__sympy-13031" \
  --run-id custom_check \
  --evaluate
```

Use `--no-prune-eval-images` to keep newly pulled `sweb.eval.*` Docker images across runs when disk space allows.

## Outputs

Each run writes isolated artifacts under `runs/<run_id>/` (gitignored):

- `predictions.jsonl` — official SWE-bench predictions format
- `run_metrics.json` — per-instance timing, tool usage, token/cost metrics, git patch stats
- `eval_reports/` — official `swebench.harness.run_evaluation` JSON report(s)
- `logs/run_evaluation/<run_id>/` — per-instance Docker build and pytest/unittest logs
- `instances/<instance_id>/` — `events.jsonl`, `stderr.log`, `last_message.md`, `patch.diff`, and (when `--keep-workspaces` is active) `workspace/`
- `summary.json` — merged official verdicts + runtime metrics
- `report.md` — human-readable capability & failure analysis report

## Notes & Fairness

- **Anti-contamination**: Each workspace is initialized with a single-commit shallow fetch of `base_commit` only (`git fetch --no-tags --depth 1 origin <base_commit>`), with `origin` removed afterward. No `patch` or `test_patch` data from the dataset is ever shown to the agent.
- **Config isolation**: `pico-agent` runs with `PICO_AGENT_HOME=runs/<run_id>/.pico_home` (`memories_enabled: false`, `hooks_enabled: false`) and `--ephemeral`, so host memories, hooks, and MCP servers do not leak into benchmark results. When `--base-url` / `--api-key-env` are passed, an isolated `runs/<run_id>/.pico_home/ai.json` referencing `${ENV_VAR}` is generated (no raw secrets written to disk).
- **Execution environment**: `pico-agent` executes on the host inside its `bwrap` sandbox while official grading executes inside task-specific Docker containers. Host Python version/dependency mismatches during local verification are therefore possible and should be distinguished from code-reasoning failures during analysis.
- **Disk hygiene**: By default (`--prune-eval-images`), newly created `sweb.eval.*` Docker images are removed after `swebench.harness.run_evaluation` completes to keep root filesystem usage safe. Pass `--no-prune-eval-images` to keep them cached.

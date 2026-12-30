#!/usr/bin/env bash
# Direct module-level unit tests for src/services/ai modules.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
source "$ROOT/tests/common/unit_test_helper.sh"

UNITS=(
  ai_runtime_core_units
  ai_execution_policy_units
  ai_file_encoding_units
  ai_compact_lifecycle_units
  ai_task_ledger_units
  ai_plugin_hook_trust_units
  ai_git_intent_units
  ai_git_webhook_units
  ai_review_units
  ai_retry_units
  ai_trace_units
  ai_workflow_units
  ai_tools_schema_validation_units
  ai_tools_args_repair_units
  ai_tools_mask_units
  ai_tools_metrics_units
  ai_memory_ranker_units
  ai_embedding_cache_units
  ai_memory_distill_units
  ai_memory_text_units
  ai_model_policy_units
  ai_policy_risk_audit_units
  ai_policy_confirmation_units
  ai_policy_engine_units
  ai_tools_schema_sanitize_units
  ai_tools_spec_registry_units
  ai_tools_router_units
  ai_tools_web_units
  ai_tools_feedback_units
  ai_model_provider_units
  loop_safety_units
  ai_config_units
)

TMP_DIR="$(mktemp -d /tmp/pico-ai-units-XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

for unit in "${UNITS[@]}"; do
  src="$ROOT/tests/unit/test_${unit}.c"
  bin="$TMP_DIR/test_${unit}"
  echo "==> ${unit}"
  pico_build_unit_test "$src" "$bin"
  "$bin"
done

echo "ALL ai unit test suites PASSED"

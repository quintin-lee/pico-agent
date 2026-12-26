#!/usr/bin/env python3
"""SWE-bench Verified evaluation harness for native pico-agent exec."""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any

IGNORE_UNTRACKED_PARTS = {
    "__pycache__",
    ".pytest_cache",
    ".mypy_cache",
    ".ruff_cache",
    ".tox",
    ".coverage",
}
IGNORE_UNTRACKED_SUFFIXES = (".pyc", ".pyo", ".egg-info")


def repo_root_from_script() -> Path:
    return Path(__file__).resolve().parents[2]


def detect_default_model(ai_config_path: Path, cli_model: str | None) -> str:
    if cli_model:
        return cli_model
    try:
        data = json.loads(ai_config_path.read_text(encoding="utf-8"))
        # Support common config layouts used by pico-agent / csilk-ai
        if isinstance(data, dict):
            if isinstance(data.get("model"), str) and data["model"].strip():
                return data["model"].strip()
            default_provider = data.get("default_provider") or data.get("provider")
            providers = data.get("providers")
            if isinstance(providers, dict):
                if isinstance(default_provider, str) and isinstance(providers.get(default_provider), dict):
                    pm = providers[default_provider].get("model") or providers[default_provider].get("default_model")
                    if isinstance(pm, str) and pm.strip():
                        return pm.strip()
                for pval in providers.values():
                    if isinstance(pval, dict):
                        pm = pval.get("model") or pval.get("default_model")
                        if isinstance(pm, str) and pm.strip():
                            return pm.strip()
            models = data.get("models")
            if isinstance(models, list) and models:
                first = models[0]
                if isinstance(first, dict) and isinstance(first.get("name"), str):
                    return first["name"].strip()
                if isinstance(first, str):
                    return first.strip()
    except Exception:
        pass
    env_model = os.environ.get("AI_MODEL", "").strip()
    return env_model or "default"


def get_git_commit(repo_root: Path) -> str:
    try:
        res = subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"],
            cwd=str(repo_root),
            capture_output=True,
            text=True,
            timeout=10,
        )
        if res.returncode == 0:
            return res.stdout.strip()
    except Exception:
        pass
    return "unknown"


def get_pico_version(pico_bin: Path) -> str:
    try:
        res = subprocess.run(
            [str(pico_bin), "--version"],
            capture_output=True,
            text=True,
            timeout=10,
        )
        out = (res.stdout or res.stderr).strip()
        return out.splitlines()[0] if out else "unknown"
    except Exception:
        return "unknown"


def get_disk_free_gb(path: str = "/") -> float:
    usage = shutil.disk_usage(path)
    return round(usage.free / (1024**3), 2)


def list_eval_docker_images() -> set[str]:
    try:
        res = subprocess.run(
            ["docker", "images", "--format", "{{.Repository}}:{{.Tag}}"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        if res.returncode != 0:
            return set()
        return {
            line.strip()
            for line in res.stdout.splitlines()
            if line.strip() and "sweb.eval." in line and "<none>" not in line
        }
    except Exception:
        return set()


def prune_new_eval_images(before_images: set[str]) -> list[str]:
    after_images = list_eval_docker_images()
    new_images = sorted(after_images - before_images)
    removed: list[str] = []
    for img in new_images:
        try:
            res = subprocess.run(
                ["docker", "rmi", img],
                capture_output=True,
                text=True,
                timeout=60,
            )
            if res.returncode == 0:
                removed.append(img)
        except Exception:
            pass
    return removed


def write_isolated_ai_config(
    pico_home: Path,
    base_url: str,
    api_key_env: str,
    model_slug: str,
) -> Path:
    if not os.environ.get(api_key_env, "").strip():
        raise SystemExit(
            f"Required API key environment variable '{api_key_env}' is unset or empty."
        )
    if not base_url.strip():
        raise SystemExit("--base-url must not be empty.")
    cfg = {
        "providers": [
            {
                "id": "openai",
                "name": "OpenAI Compatible",
                "driver": "openai",
                "api_key": f"${{{api_key_env}}}",
                "base_url": base_url.strip(),
                "models": [model_slug],
            }
        ],
        "default_provider": "openai",
        "default_model": model_slug,
        "context_size": 20,
        "system_prompt": "You are a helpful general-purpose assistant.",
        "privacy_mode": "full",
        "vector": {
            "driver": "none",
            "endpoint": "",
            "api_key": "",
            "collection": "pico_agent_memories",
        },
    }
    out_path = pico_home / "ai.json"
    out_path.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    return out_path


def select_instances(
    dataset_rows: list[dict[str, Any]],
    limit: int,
    selection: str,
    instance_ids_arg: str | None,
    seed: int = 42,
) -> list[dict[str, Any]]:
    if instance_ids_arg:
        wanted = [x.strip() for x in instance_ids_arg.split(",") if x.strip()]
        by_id = {row["instance_id"]: row for row in dataset_rows}
        missing = [iid for iid in wanted if iid not in by_id]
        if missing:
            raise SystemExit(f"Instance ID(s) not found in dataset: {', '.join(missing)}")
        return [by_id[iid] for iid in wanted]

    if limit <= 0 or limit >= len(dataset_rows):
        return list(dataset_rows)

    if selection == "first":
        return list(dataset_rows[:limit])

    # Stratified deterministic selection: round-robin across distinct repositories
    rng = random.Random(seed)
    by_repo: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for row in dataset_rows:
        by_repo[row["repo"]].append(row)

    repo_names = sorted(by_repo.keys())
    rng.shuffle(repo_names)
    for rname in repo_names:
        by_repo[rname].sort(key=lambda r: r["instance_id"])
        rng.shuffle(by_repo[rname])

    picked: list[dict[str, Any]] = []
    idx = 0
    while len(picked) < limit:
        added_any = False
        for rname in repo_names:
            if idx < len(by_repo[rname]):
                picked.append(by_repo[rname][idx])
                added_any = True
                if len(picked) >= limit:
                    break
        if not added_any:
            break
        idx += 1
    return picked


def run_cmd(
    cmd: list[str],
    cwd: Path | None = None,
    timeout: int = 180,
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def checkout_base_commit(
    repo: str,
    base_commit: str,
    ws_dir: Path,
    mirror_cache_dir: Path,
) -> dict[str, Any]:
    """Check out strictly the single base_commit without future history/tags."""
    if ws_dir.exists():
        shutil.rmtree(ws_dir)
    ws_dir.mkdir(parents=True, exist_ok=True)
    remote_url = f"https://github.com/{repo}.git"

    # Primary strategy: single-commit shallow fetch of base_commit only
    method = "shallow_fetch"
    try:
        r_init = run_cmd(["git", "init", "-q"], cwd=ws_dir, timeout=30)
        if r_init.returncode != 0:
            raise RuntimeError(f"git init failed: {r_init.stderr.strip()}")
        r_add = run_cmd(["git", "remote", "add", "origin", remote_url], cwd=ws_dir, timeout=30)
        if r_add.returncode != 0:
            raise RuntimeError(f"git remote add failed: {r_add.stderr.strip()}")
        r_fetch = run_cmd(
            ["git", "fetch", "--no-tags", "--depth", "1", "origin", base_commit],
            cwd=ws_dir,
            timeout=240,
        )
        if r_fetch.returncode != 0:
            raise RuntimeError(f"shallow fetch failed: {r_fetch.stderr.strip()}")
        r_co = run_cmd(["git", "checkout", "-q", "--detach", "FETCH_HEAD"], cwd=ws_dir, timeout=60)
        if r_co.returncode != 0:
            raise RuntimeError(f"git checkout failed: {r_co.stderr.strip()}")
        run_cmd(["git", "remote", "remove", "origin"], cwd=ws_dir, timeout=30)
    except Exception as shallow_err:
        # Fallback: cached bare mirror + single-commit git archive export (zero future commits in ws)
        method = "mirror_archive"
        shutil.rmtree(ws_dir)
        ws_dir.mkdir(parents=True, exist_ok=True)
        mirror_cache_dir.mkdir(parents=True, exist_ok=True)
        mirror_path = mirror_cache_dir / f"{repo.replace('/', '__')}.git"
        if not mirror_path.exists():
            r_clone = run_cmd(
                ["git", "clone", "--bare", "--filter=blob:none", remote_url, str(mirror_path)],
                timeout=300,
            )
            if r_clone.returncode != 0:
                raise RuntimeError(
                    f"shallow_fetch error ({shallow_err}); mirror clone failed: {r_clone.stderr.strip()}"
                )
        # Ensure commit exists in mirror
        r_cat = run_cmd(["git", "cat-file", "-e", f"{base_commit}^{{commit}}"], cwd=mirror_path, timeout=30)
        if r_cat.returncode != 0:
            r_mf = run_cmd(["git", "fetch", "origin", base_commit], cwd=mirror_path, timeout=240)
            if r_mf.returncode != 0:
                raise RuntimeError(
                    f"shallow_fetch error ({shallow_err}); mirror fetch failed: {r_mf.stderr.strip()}"
                )
        archive_proc = subprocess.Popen(
            ["git", "archive", "--format=tar", base_commit],
            cwd=str(mirror_path),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        untar_proc = subprocess.Popen(
            ["tar", "-xf", "-", "-C", str(ws_dir)],
            stdin=archive_proc.stdout,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        assert archive_proc.stdout is not None
        archive_proc.stdout.close()
        _, untar_err = untar_proc.communicate(timeout=180)
        _, arch_err = archive_proc.communicate(timeout=60)
        if archive_proc.returncode != 0 or untar_proc.returncode != 0:
            raise RuntimeError(
                f"archive export failed: arch={arch_err.decode(errors='replace')} "
                f"tar={untar_err.decode(errors='replace')}"
            )
        run_cmd(["git", "init", "-q"], cwd=ws_dir, timeout=30)
        run_cmd(["git", "config", "user.name", "swebench-eval"], cwd=ws_dir, timeout=15)
        run_cmd(["git", "config", "user.email", "eval@local"], cwd=ws_dir, timeout=15)
        run_cmd(["git", "add", "-A"], cwd=ws_dir, timeout=120)
        r_cm = run_cmd(
            ["git", "commit", "-q", "--no-verify", "-m", f"base_commit {base_commit}"],
            cwd=ws_dir,
            timeout=120,
        )
        if r_cm.returncode != 0:
            raise RuntimeError(f"fallback git commit failed: {r_cm.stderr.strip()}")

    r_cnt = run_cmd(["git", "rev-list", "--count", "HEAD"], cwd=ws_dir, timeout=30)
    commit_count = int(r_cnt.stdout.strip()) if r_cnt.returncode == 0 and r_cnt.stdout.strip().isdigit() else -1
    r_head = run_cmd(["git", "rev-parse", "HEAD"], cwd=ws_dir, timeout=15)
    return {
        "checkout_method": method,
        "head_commit": r_head.stdout.strip() if r_head.returncode == 0 else "",
        "commit_count": commit_count,
    }


def build_prompt(row: dict[str, Any]) -> str:
    return (
        f"You are fixing a real bug/issue in the repository `{row['repo']}` "
        f"(SWE-bench instance `{row['instance_id']}`).\n\n"
        f"## Problem Statement\n\n{row['problem_statement'].strip()}\n\n"
        "## Instructions\n"
        "1. Explore the repository and locate the root cause of the problem.\n"
        "2. Implement a clean, minimal, well-scoped fix directly in the repository source files early—do NOT exhaust the turn budget on environment setup.\n"
        "3. This runs in an offline sandbox with no outbound network and read-only $HOME/system paths; do NOT run pip/apt/pacman installs or curl/wget/git-fetch.\n"
        "4. Verify your changes as best you can with existing tooling without leaving temporary files or debug scripts behind.\n"
        "5. Do NOT run `git commit` or modify git history/remotes.\n"
        "6. In your final response, concisely summarize the root cause and the exact files/changes made.\n"
    )


def _is_ignored_untracked(rel_path: str) -> bool:
    p = Path(rel_path)
    if any(part in IGNORE_UNTRACKED_PARTS for part in p.parts):
        return True
    if rel_path.endswith(IGNORE_UNTRACKED_SUFFIXES):
        return True
    if any(part.endswith(".egg-info") for part in p.parts):
        return True
    return False


def _run_git(ws_dir: Path, argv: list[str], timeout: int) -> subprocess.CompletedProcess[str] | None:
    """Run a git command; return None on timeout or any failure so a single
    slow/huge workspace can never abort the whole evaluation run."""
    try:
        return subprocess.run(
            argv,
            cwd=str(ws_dir),
            capture_output=True,
            text=True,
            errors="replace",
            timeout=timeout,
        )
    except (subprocess.TimeoutExpired, OSError):
        return None


def extract_git_patch(ws_dir: Path) -> tuple[str, list[str]]:
    patch = ""
    r_diff = _run_git(ws_dir, ["git", "diff", "HEAD"], 60)
    if r_diff is not None and r_diff.returncode == 0:
        patch = r_diff.stdout

    untracked: list[str] = []
    r_status = _run_git(ws_dir, ["git", "status", "--porcelain", "-uall"], 30)
    if r_status is not None and r_status.returncode == 0:
        for line in r_status.stdout.splitlines():
            if line.startswith("?? "):
                rel = line[3:].strip().strip('"')
                if rel and not _is_ignored_untracked(rel):
                    untracked.append(rel)
    return patch, untracked


def _tool_result_is_error(result_raw: Any) -> bool:
    if result_raw is None:
        return False
    obj: Any = result_raw
    if isinstance(result_raw, str):
        s = result_raw.strip()
        if not s:
            return False
        try:
            obj = json.loads(s)
        except Exception:
            return False
    if isinstance(obj, dict):
        if obj.get("ok") is False or obj.get("success") is False or obj.get("is_error") is True:
            return True
        if obj.get("error"):
            return True
        ec = obj.get("exit_code")
        if isinstance(ec, (int, float)) and ec != 0:
            return True
    return False


def parse_events_jsonl(events_path: Path) -> dict[str, Any]:
    tool_counts: Counter[str] = Counter()
    tool_errors: Counter[str] = Counter()
    errors: list[str] = []
    compactions = 0
    retries = 0
    non_json_lines = 0
    done_event: dict[str, Any] = {}

    if not events_path.exists():
        return {
            "tool_calls_total": 0,
            "tool_counts": {},
            "tool_errors": {},
            "compactions": 0,
            "retries": 0,
            "errors": [],
            "non_json_lines": 0,
            "finish_reason": "",
            "iterations": 0,
            "prompt_tokens": 0,
            "cached_tokens": 0,
            "completion_tokens": 0,
            "reasoning_tokens": 0,
            "total_tokens": 0,
            "cost_usd": 0.0,
            "elapsed_ms": 0,
        }

    with events_path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                ev = json.loads(line)
            except Exception:
                non_json_lines += 1
                continue
            if not isinstance(ev, dict):
                continue
            etype = ev.get("type", "")
            if etype == "tool_call":
                name = str(ev.get("name") or "unknown")
                tool_counts[name] += 1
            elif etype == "tool_result":
                name = str(ev.get("name") or "unknown")
                if _tool_result_is_error(ev.get("result")):
                    tool_errors[name] += 1
            elif etype == "session.compacted":
                compactions += 1
            elif etype == "turn.retry":
                retries += 1
            elif etype == "error":
                msg = str(ev.get("message") or ev)
                errors.append(msg[:500])
            elif etype == "done":
                done_event = ev

    return {
        "tool_calls_total": int(sum(tool_counts.values())),
        "tool_counts": dict(tool_counts.most_common()),
        "tool_errors": dict(tool_errors.most_common()),
        "compactions": compactions,
        "retries": retries,
        "errors": errors,
        "non_json_lines": non_json_lines,
        "finish_reason": str(done_event.get("finish_reason") or ""),
        "iterations": int(done_event.get("iterations") or 0),
        "prompt_tokens": int(done_event.get("prompt_tokens") or 0),
        "cached_tokens": int(done_event.get("cached_tokens") or 0),
        "completion_tokens": int(done_event.get("completion_tokens") or 0),
        "reasoning_tokens": int(done_event.get("reasoning_tokens") or 0),
        "total_tokens": int(done_event.get("total_tokens") or 0),
        "cost_usd": float(done_event.get("cost_usd") or 0.0),
        "elapsed_ms": int(done_event.get("elapsed_ms") or 0),
    }


def run_pico_instance(
    row: dict[str, Any],
    args: argparse.Namespace,
    run_dir: Path,
    pico_home: Path,
    effective_ai_config: Path,
    mirror_cache_dir: Path,
    model_name: str,
) -> dict[str, Any]:
    iid = row["instance_id"]
    repo = row["repo"]
    inst_dir = run_dir / "instances" / iid
    inst_dir.mkdir(parents=True, exist_ok=True)
    ws_dir = inst_dir / "workspace"
    events_path = inst_dir / "events.jsonl"
    stderr_path = inst_dir / "stderr.log"
    last_msg_path = inst_dir / "last_message.md"
    patch_path = inst_dir / "patch.diff"
    prompt_path = inst_dir / "prompt.md"

    prompt = build_prompt(row)
    prompt_path.write_text(prompt, encoding="utf-8")

    started_at = time.time()
    rec: dict[str, Any] = {
        "instance_id": iid,
        "repo": repo,
        "base_commit": row["base_commit"],
        "model": model_name,
        "status": "error",
        "exit_code": None,
        "timed_out": False,
        "duration_s": 0.0,
        "patch_bytes": 0,
        "patch_lines": 0,
        "untracked_files": [],
        "checkout": {},
        "events": {},
        "error_message": "",
    }

    try:
        rec["checkout"] = checkout_base_commit(repo, row["base_commit"], ws_dir, mirror_cache_dir)
    except Exception as exc:
        rec["status"] = "checkout_error"
        rec["error_message"] = str(exc)
        rec["duration_s"] = round(time.time() - started_at, 2)
        patch_path.write_text("", encoding="utf-8")
        return rec

    cmd = [
        str(Path(args.pico_bin).resolve()),
        "exec",
        "-C",
        str(ws_dir),
        "--auto",
        "--ephemeral",
        "--config",
        str(effective_ai_config.resolve()),
        "--max-turns",
        str(args.max_turns),
        "--json",
        "-o",
        str(last_msg_path),
    ]
    if args.provider:
        cmd.extend(["--provider", args.provider])
    if args.model:
        cmd.extend(["--model", args.model])
    if args.effort:
        cmd.extend(["--effort", args.effort])
    cmd.append("-")

    env = os.environ.copy()
    env["PICO_AGENT_HOME"] = str(pico_home)
    # Strip the eval harness's own .venv/bin from PATH so workspace shells resolve system Python
    venv_bin = str(Path(sys.executable).resolve().parent)
    harness_venv_bin = str((Path(__file__).resolve().parent / ".venv" / "bin").resolve())
    path_parts = env.get("PATH", "").split(os.pathsep)
    cleaned_parts = [
        p for p in path_parts
        if p and str(Path(p).resolve()) not in {venv_bin, harness_venv_bin}
    ]
    env["PATH"] = os.pathsep.join(cleaned_parts)
    env.pop("VIRTUAL_ENV", None)

    timed_out = False
    exit_code: int | None = None
    with events_path.open("w", encoding="utf-8") as fout, stderr_path.open("w", encoding="utf-8") as ferr:
        proc = subprocess.Popen(
            cmd,
            cwd=str(ws_dir),
            stdin=subprocess.PIPE,
            stdout=fout,
            stderr=ferr,
            env=env,
            text=True,
            start_new_session=True,
        )
        try:
            assert proc.stdin is not None
            proc.stdin.write(prompt)
            proc.stdin.close()
        except BrokenPipeError:
            pass

        try:
            exit_code = proc.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                exit_code = proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                exit_code = proc.wait(timeout=10)

    duration_s = round(time.time() - started_at, 2)
    events = parse_events_jsonl(events_path)
    patch, untracked = extract_git_patch(ws_dir)
    patch_path.write_text(patch, encoding="utf-8")

    rec["exit_code"] = exit_code
    rec["timed_out"] = timed_out
    rec["duration_s"] = duration_s
    rec["patch_bytes"] = len(patch.encode("utf-8"))
    rec["patch_lines"] = len(patch.splitlines()) if patch else 0
    rec["untracked_files"] = untracked
    rec["events"] = events
    if timed_out:
        rec["status"] = "timeout"
        rec["error_message"] = f"exceeded timeout of {args.timeout}s"
    elif exit_code == 0:
        rec["status"] = "ok"
    else:
        rec["status"] = "exec_error"
        if events.get("errors"):
            rec["error_message"] = events["errors"][-1]
        elif stderr_path.exists():
            tail = stderr_path.read_text(encoding="utf-8", errors="replace").strip().splitlines()
            rec["error_message"] = tail[-1][:400] if tail else f"exit code {exit_code}"

    if not args.keep_workspaces and ws_dir.exists():
        shutil.rmtree(ws_dir, ignore_errors=True)

    return rec


def load_existing_predictions(predictions_path: Path) -> dict[str, dict[str, Any]]:
    preds: dict[str, dict[str, Any]] = {}
    if not predictions_path.exists():
        return preds
    with predictions_path.open("r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
                if isinstance(obj, dict) and "instance_id" in obj:
                    preds[obj["instance_id"]] = obj
            except Exception:
                continue
    return preds


def write_predictions(predictions_path: Path, preds_by_id: dict[str, dict[str, Any]]) -> None:
    tmp = predictions_path.with_suffix(".jsonl.tmp")
    with tmp.open("w", encoding="utf-8") as f:
        for iid in sorted(preds_by_id.keys()):
            f.write(json.dumps(preds_by_id[iid], ensure_ascii=False) + "\n")
    tmp.replace(predictions_path)


def find_official_report(run_dir: Path, eval_reports_dir: Path, run_id: str) -> Path | None:
    candidates: list[Path] = []
    for base in (eval_reports_dir, run_dir):
        if not base.exists():
            continue
        for p in base.rglob("*.json"):
            if run_id in p.name:
                candidates.append(p)
    # Prefer files containing official SWE-bench keys
    scored: list[tuple[int, float, Path]] = []
    for p in candidates:
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
        except Exception:
            continue
        if isinstance(data, dict) and "resolved_ids" in data and "unresolved_ids" in data:
            score = 2 if eval_reports_dir in p.parents else 1
            scored.append((score, p.stat().st_mtime, p))
    if not scored:
        return None
    scored.sort(key=lambda t: (t[0], t[1]), reverse=True)
    return scored[0][2]


def run_official_evaluation(
    args: argparse.Namespace,
    run_dir: Path,
    predictions_path: Path,
    instance_ids: list[str],
) -> tuple[int, Path | None, str, list[str]]:
    eval_reports_dir = run_dir / "eval_reports"
    eval_reports_dir.mkdir(parents=True, exist_ok=True)
    eval_log_path = run_dir / "eval_harness.log"

    before_images = list_eval_docker_images() if args.prune_eval_images else set()

    cmd = [
        sys.executable,
        "-m",
        "swebench.harness.run_evaluation",
        "--dataset_name",
        args.dataset,
        "--split",
        args.split,
        "--predictions_path",
        str(predictions_path.resolve()),
        "--max_workers",
        str(args.eval_workers),
        "--run_id",
        args.run_id,
        "--report_dir",
        str(eval_reports_dir.resolve()),
    ]
    if instance_ids:
        cmd.extend(["--instance_ids", *sorted(instance_ids)])

    print(f"[eval] Running official SWE-bench harness: {' '.join(cmd)}", flush=True)
    with eval_log_path.open("w", encoding="utf-8") as flog:
        proc = subprocess.run(
            cmd,
            cwd=str(run_dir),
            stdout=flog,
            stderr=subprocess.STDOUT,
            text=True,
        )

    pruned_images: list[str] = []
    if args.prune_eval_images:
        pruned_images = prune_new_eval_images(before_images)
        if pruned_images:
            print(f"[eval] Pruned {len(pruned_images)} new Docker image(s): {', '.join(pruned_images)}", flush=True)

    report_path = find_official_report(run_dir, eval_reports_dir, args.run_id)
    return proc.returncode, report_path, str(eval_log_path), pruned_images


def generate_summary_and_report(
    run_dir: Path,
    meta: dict[str, Any],
    metrics_by_id: dict[str, dict[str, Any]],
    official_report_path: Path | None,
    eval_exit_code: int | None,
) -> tuple[Path, Path]:
    official: dict[str, Any] = {}
    if official_report_path and official_report_path.exists():
        official = json.loads(official_report_path.read_text(encoding="utf-8"))

    resolved_ids = set(official.get("resolved_ids", []))
    unresolved_ids = set(official.get("unresolved_ids", []))
    error_ids = set(official.get("error_ids", []))
    empty_patch_ids = set(official.get("empty_patch_ids", []))

    rows_out: list[dict[str, Any]] = []
    agg_tools: Counter[str] = Counter()
    agg_tool_errs: Counter[str] = Counter()
    total_tokens = 0
    total_prompt_tokens = 0
    total_completion_tokens = 0
    total_cached_tokens = 0
    total_cost = 0.0
    total_duration = 0.0

    for iid in sorted(metrics_by_id.keys()):
        m = metrics_by_id[iid]
        ev = m.get("events") or {}
        if official:
            if iid in resolved_ids:
                verdict = "RESOLVED"
            elif iid in empty_patch_ids:
                verdict = "EMPTY_PATCH"
            elif iid in error_ids:
                verdict = "HARNESS_ERROR"
            elif iid in unresolved_ids:
                verdict = "UNRESOLVED"
            else:
                verdict = "NOT_GRADED"
        else:
            verdict = "GENERATED" if m.get("patch_bytes", 0) > 0 else "EMPTY_PATCH"

        notes_parts: list[str] = []
        if m.get("status") != "ok":
            notes_parts.append(str(m.get("status")))
        if m.get("error_message"):
            notes_parts.append(str(m["error_message"])[:120])
        if ev.get("finish_reason") and ev.get("finish_reason") != "stop":
            notes_parts.append(f"finish={ev['finish_reason']}")
        if ev.get("compactions"):
            notes_parts.append(f"compactions={ev['compactions']}")
        if ev.get("retries"):
            notes_parts.append(f"retries={ev['retries']}")
        if m.get("untracked_files"):
            notes_parts.append(f"untracked={len(m['untracked_files'])}")

        for tn, tc in (ev.get("tool_counts") or {}).items():
            agg_tools[tn] += int(tc)
        for tn, tc in (ev.get("tool_errors") or {}).items():
            agg_tool_errs[tn] += int(tc)

        total_tokens += int(ev.get("total_tokens") or 0)
        total_prompt_tokens += int(ev.get("prompt_tokens") or 0)
        total_completion_tokens += int(ev.get("completion_tokens") or 0)
        total_cached_tokens += int(ev.get("cached_tokens") or 0)
        total_cost += float(ev.get("cost_usd") or 0.0)
        total_duration += float(m.get("duration_s") or 0.0)

        rows_out.append(
            {
                "instance_id": iid,
                "repo": m.get("repo", ""),
                "verdict": verdict,
                "exec_status": m.get("status", ""),
                "duration_s": m.get("duration_s", 0.0),
                "iterations": ev.get("iterations", 0),
                "tool_calls": ev.get("tool_calls_total", 0),
                "tool_errors": sum((ev.get("tool_errors") or {}).values()),
                "total_tokens": ev.get("total_tokens", 0),
                "prompt_tokens": ev.get("prompt_tokens", 0),
                "cached_tokens": ev.get("cached_tokens", 0),
                "completion_tokens": ev.get("completion_tokens", 0),
                "cost_usd": ev.get("cost_usd", 0.0),
                "patch_lines": m.get("patch_lines", 0),
                "patch_bytes": m.get("patch_bytes", 0),
                "notes": "; ".join(notes_parts),
            }
        )

    n_total = len(rows_out)
    n_resolved = sum(1 for r in rows_out if r["verdict"] == "RESOLVED")
    n_non_empty = sum(1 for r in rows_out if r["patch_bytes"] > 0)
    resolve_rate = round((n_resolved / n_total) * 100.0, 2) if n_total else 0.0

    summary = {
        "metadata": meta,
        "eval_exit_code": eval_exit_code,
        "official_report_path": str(official_report_path) if official_report_path else None,
        "counts": {
            "total": n_total,
            "resolved": n_resolved if official else None,
            "unresolved": len(unresolved_ids) if official else None,
            "empty_patch": n_total - n_non_empty,
            "harness_error": len(error_ids) if official else None,
            "non_empty_patch": n_non_empty,
            "resolve_rate_pct": resolve_rate if official else None,
        },
        "totals": {
            "duration_s": round(total_duration, 2),
            "total_tokens": total_tokens,
            "prompt_tokens": total_prompt_tokens,
            "cached_tokens": total_cached_tokens,
            "completion_tokens": total_completion_tokens,
            "cost_usd": round(total_cost, 6),
            "tool_calls": dict(agg_tools.most_common()),
            "tool_errors": dict(agg_tool_errs.most_common()),
        },
        "instances": rows_out,
    }

    summary_path = run_dir / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    lines: list[str] = [
        f"# SWE-bench Verified Report — `{meta['run_id']}`",
        "",
    ]
    if official:
        lines.append(f"**Resolved: {n_resolved} / {n_total} ({resolve_rate:.1f}%)**")
    else:
        lines.append(f"**Patches generated: {n_non_empty} / {n_total}** (official Docker grading not run)")
    lines.extend(
        [
            "",
            "## Configuration & Environment",
            "",
            f"- Dataset: `{meta['dataset']}` (`{meta['split']}`)",
            f"- Selection: `{meta['selection']}` (limit={meta['limit']}, seed={meta['seed']})",
            f"- Model: `{meta['model_name_or_path']}`",
            f"- pico-agent version: `{meta['pico_version']}` (git `{meta['repo_commit']}`)",
            f"- Max turns: `{meta['max_turns']}` | Timeout: `{meta['timeout']}s`",
            f"- Sandbox/Approval: `--auto` (`workspace-write` + `approval=never`), isolated `PICO_AGENT_HOME`",
            f"- Disk free on `/`: before `{meta.get('disk_free_before_gb')} GB` / after `{meta.get('disk_free_after_gb')} GB`",
            f"- Total agent duration: `{round(total_duration, 1)}s` | Total tokens: `{total_tokens}` (cached `{total_cached_tokens}`)",
        ]
    )
    if official_report_path:
        lines.append(f"- Official report: `{official_report_path}`")
    lines.extend(
        [
            "",
            "## Per-Instance Results",
            "",
            "| Instance | Repo | Verdict | Time (s) | Iters | Tools (Err) | Tokens | Patch Lines | Notes |",
            "|---|---|---|---:|---:|---:|---:|---:|---|",
        ]
    )
    for r in rows_out:
        notes_clean = r["notes"].replace("|", "\\|").replace("\n", " ")
        lines.append(
            f"| `{r['instance_id']}` | `{r['repo']}` | **{r['verdict']}** | "
            f"{r['duration_s']:.1f} | {r['iterations']} | {r['tool_calls']} ({r['tool_errors']}) | "
            f"{r['total_tokens']} | {r['patch_lines']} | {notes_clean} |"
        )

    lines.extend(["", "## Tool Usage Breakdown", ""])
    if agg_tools:
        lines.append("| Tool | Calls | Errors |")
        lines.append("|---|---:|---:|")
        for tn, tc in agg_tools.most_common():
            lines.append(f"| `{tn}` | {tc} | {agg_tool_errs.get(tn, 0)} |")
    else:
        lines.append("_No tool calls recorded._")

    if official:
        lines.extend(["", "## Diagnostic Paths", ""])
        for r in rows_out:
            if r["verdict"] != "RESOLVED":
                iid = r["instance_id"]
                lines.append(
                    f"- `{iid}` ({r['verdict']}): "
                    f"`instances/{iid}/events.jsonl`, `instances/{iid}/patch.diff`, "
                    f"`instances/{iid}/stderr.log`, "
                    f"`logs/run_evaluation/{meta['run_id']}/`"
                )

    report_path = run_dir / "report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return summary_path, report_path


def parse_args() -> argparse.Namespace:
    repo_root = repo_root_from_script()
    default_run_id = dt.datetime.now().strftime("smoke_%Y%m%d_%H%M%S")
    parser = argparse.ArgumentParser(description="Run SWE-bench Verified with pico-agent exec.")
    parser.add_argument("--dataset", default="SWE-bench/SWE-bench_Verified")
    parser.add_argument("--split", default="test")
    parser.add_argument("--limit", type=int, default=5)
    parser.add_argument("--selection", choices=("stratified", "first"), default="stratified")
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--instance-ids", default=None, help="Comma-separated explicit instance IDs")
    parser.add_argument("--run-id", default=default_run_id)
    parser.add_argument("--pico-bin", default=str(repo_root / "build" / "pico-agent"))
    parser.add_argument("--ai-config", default=str(repo_root / "config" / "ai.json"))
    parser.add_argument("--base-url", default=None, help="OpenAI-compatible base URL for isolated ai.json")
    parser.add_argument("--api-key-env", default=None, help="Env var name holding the API key for isolated ai.json")
    parser.add_argument("--model", default=None)
    parser.add_argument("--provider", default=None)
    parser.add_argument("--effort", default=None)
    parser.add_argument("--max-turns", type=int, default=35)
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--evaluate", action="store_true")
    parser.add_argument("--eval-workers", type=int, default=1)
    parser.add_argument(
        "--prune-eval-images",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Remove newly created sweb.eval.* Docker images after evaluation (default: true).",
    )
    parser.add_argument(
        "--keep-workspaces",
        action=argparse.BooleanOptionalAction,
        default=None,
        help="Keep per-instance git workspaces (default: true when limit <= 10, else false).",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    script_dir = Path(__file__).resolve().parent
    repo_root = repo_root_from_script()
    pico_bin = Path(args.pico_bin).resolve()
    ai_config = Path(args.ai_config).resolve()

    if not pico_bin.exists():
        raise SystemExit(f"pico-agent binary not found: {pico_bin}")
    if not ai_config.exists():
        raise SystemExit(f"AI config not found: {ai_config}")

    if args.keep_workspaces is None:
        args.keep_workspaces = (args.limit <= 10) or bool(args.instance_ids)

    model_slug = detect_default_model(ai_config, args.model)
    model_name_or_path = f"pico-agent/{model_slug}"

    run_dir = script_dir / "runs" / args.run_id
    run_dir.mkdir(parents=True, exist_ok=True)
    pico_home = run_dir / ".pico_home"
    pico_home.mkdir(parents=True, exist_ok=True)
    (pico_home / "config.json").write_text(
        json.dumps({"memories_enabled": False, "hooks_enabled": False}, indent=2) + "\n",
        encoding="utf-8",
    )
    api_key_env_used: str | None = None
    if args.base_url or args.api_key_env:
        api_key_env_used = args.api_key_env or "AI_API_KEY"
        base_url_used = args.base_url or os.environ.get("AI_API_ENDPOINT", "")
        effective_ai_config = write_isolated_ai_config(
            pico_home, base_url_used, api_key_env_used, model_slug
        )
    else:
        effective_ai_config = ai_config
    mirror_cache_dir = script_dir / "cache" / "mirrors"
    predictions_path = run_dir / "predictions.jsonl"
    metrics_path = run_dir / "run_metrics.json"

    disk_before = get_disk_free_gb("/")
    print(f"[init] run_id={args.run_id} model={model_name_or_path} disk_free_/={disk_before}GB", flush=True)

    # Load dataset lazily so --help is fast
    from datasets import load_dataset

    print(f"[data] Loading {args.dataset} ({args.split})...", flush=True)
    ds = load_dataset(args.dataset, split=args.split)
    all_rows = [dict(r) for r in ds]
    selected = select_instances(
        all_rows,
        limit=args.limit,
        selection=args.selection,
        instance_ids_arg=args.instance_ids,
        seed=args.seed,
    )
    print(
        f"[data] Selected {len(selected)} instance(s): "
        + ", ".join(f"{r['instance_id']} ({r['repo']})" for r in selected),
        flush=True,
    )

    preds_by_id = load_existing_predictions(predictions_path) if args.resume else {}
    metrics_by_id: dict[str, dict[str, Any]] = {}
    if args.resume and metrics_path.exists():
        try:
            loaded_m = json.loads(metrics_path.read_text(encoding="utf-8"))
            if isinstance(loaded_m, dict):
                metrics_by_id = loaded_m
        except Exception:
            pass

    for idx, row in enumerate(selected, start=1):
        iid = row["instance_id"]
        if args.resume and iid in preds_by_id:
            print(f"[{idx}/{len(selected)}] Skipping already predicted {iid}", flush=True)
            continue

        print(f"[{idx}/{len(selected)}] Running {iid} ({row['repo']} @ {row['base_commit'][:10]})...", flush=True)
        try:
            rec = run_pico_instance(
                row, args, run_dir, pico_home, effective_ai_config, mirror_cache_dir, model_name_or_path
            )
        except Exception as exc:
            print(f"    -> status=instance_error error={type(exc).__name__}: {exc}", flush=True)
            rec = {
                "instance_id": iid,
                "status": "instance_error",
                "error_message": f"{type(exc).__name__}: {exc}",
                "duration_s": 0.0,
                "patch_lines": 0,
            }
        metrics_by_id[iid] = rec

        patch_text = (run_dir / "instances" / iid / "patch.diff").read_text(encoding="utf-8")
        preds_by_id[iid] = {
            "instance_id": iid,
            "model_name_or_path": model_name_or_path,
            "model_patch": patch_text,
        }
        write_predictions(predictions_path, preds_by_id)
        metrics_path.write_text(json.dumps(metrics_by_id, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

        ev = rec.get("events") or {}
        print(
            f"    -> status={rec['status']} time={rec['duration_s']}s "
            f"iters={ev.get('iterations', 0)} tools={ev.get('tool_calls_total', 0)} "
            f"tokens={ev.get('total_tokens', 0)} patch_lines={rec['patch_lines']}",
            flush=True,
        )

    eval_exit_code: int | None = None
    official_report_path: Path | None = None
    pruned_images: list[str] = []
    if args.evaluate:
        eval_exit_code, official_report_path, eval_log_path, pruned_images = run_official_evaluation(
            args, run_dir, predictions_path, list(preds_by_id.keys())
        )
        print(
            f"[eval] exit_code={eval_exit_code} report={official_report_path} log={eval_log_path}",
            flush=True,
        )

    disk_after = get_disk_free_gb("/")
    meta = {
        "run_id": args.run_id,
        "dataset": args.dataset,
        "split": args.split,
        "selection": args.selection,
        "limit": args.limit,
        "seed": args.seed,
        "model_name_or_path": model_name_or_path,
        "pico_bin": str(pico_bin),
        "pico_version": get_pico_version(pico_bin),
        "repo_commit": get_git_commit(repo_root),
        "ai_config": str(effective_ai_config),
        "api_base_url": args.base_url,
        "api_key_env": api_key_env_used,
        "max_turns": args.max_turns,
        "timeout": args.timeout,
        "prune_eval_images": args.prune_eval_images,
        "pruned_images_count": len(pruned_images),
        "disk_free_before_gb": disk_before,
        "disk_free_after_gb": disk_after,
        "generated_at": dt.datetime.now(dt.timezone.utc).isoformat(),
    }
    summary_path, report_path = generate_summary_and_report(
        run_dir, meta, metrics_by_id, official_report_path, eval_exit_code
    )
    print(f"[done] summary={summary_path}", flush=True)
    print(f"[done] report={report_path}", flush=True)

    if args.evaluate and eval_exit_code not in (None, 0):
        return int(eval_exit_code)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

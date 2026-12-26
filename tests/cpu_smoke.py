#!/usr/bin/env python3
"""Run end-to-end CPU inference through the public API and production CLI."""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tiny_model import write_tiny_llama, write_tiny_qwen35


def run_model(model, label, env, check_plan=False):
    api_cmd = [
        os.path.join(ROOT, "tests", "testsuite"),
        "test_kl_cpu", model,
    ]
    try:
        api = subprocess.run(
            api_cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace", timeout=120, check=False,
        )
    except subprocess.TimeoutExpired as exc:
        output = exc.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", "replace")
        raise SystemExit(f"{label} CPU API inference timed out after 120s:\n{output}")
    if (api.returncode != 0 or
            "cpu backend: passed (0 failures)" not in api.stdout):
        raise SystemExit(
            f"{label} public C API CPU inference failed (exit={api.returncode}):\n"
            f"{api.stdout}"
        )
    print(f"{label} public C API CPU inference passed")

    if check_plan:
        plan_cmd = [
            os.path.join(ROOT, "tools", "kepler"), "--json", "info", model,
            "--ctx", "256",
        ]
        plan = subprocess.run(
            plan_cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace", timeout=30, check=False,
        )
        try:
            plan_json = json.loads(plan.stdout.strip().splitlines()[-1])
        except (ValueError, IndexError):
            plan_json = None
        if (plan.returncode != 0 or not isinstance(plan_json, dict) or
                plan_json.get("arch") != "llama" or
                plan_json.get("supported") is not True or
                plan_json.get("cpu_only") is not True):
            raise SystemExit(
                "Llama planner must identify a supported CPU-only architecture:\n"
                f"{plan.stdout}"
            )
        print("Llama planner identifies supported CPU-only architecture")

    cmd = [
        os.path.join(ROOT, "tools", "chat"),
        "--model", model, "-p", "hi", "-q", "--raw",
        "--n-gpu-layers", "0", "--ctx", "256", "-n", "1",
        "--format", "json",
    ]
    try:
        proc = subprocess.run(
            cmd, cwd=ROOT, env=env, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace", timeout=120, check=False,
        )
    except subprocess.TimeoutExpired as exc:
        output = exc.stdout or ""
        if isinstance(output, bytes):
            output = output.decode("utf-8", "replace")
        raise SystemExit(f"{label} CPU inference timed out after 120s:\n{output}")

    result = None
    if proc.stdout.strip():
        try:
            result = json.loads(proc.stdout.strip().splitlines()[-1])
        except (ValueError, IndexError):
            pass
    if (proc.returncode != 0 or not isinstance(result, dict) or
            result.get("exit_code") != 0 or result.get("error") or
            not isinstance(result.get("answer"), str) or
            result.get("gtok", 0) < 1):
        raise SystemExit(
            f"{label} CPU inference failed; expected JSON output with at least "
            f"one generated token (exit={proc.returncode}):\n{proc.stdout}"
        )
    print(f"{label} CPU inference passed: generated "
          f"{result['gtok']} token(s) from synthetic GGUF")


def main():
    with tempfile.TemporaryDirectory(prefix="kepler-cpu-smoke-") as tmp:
        env = os.environ.copy()
        env.update({
            "KLLM_CPU": "1",
            "KLLM_CHAT_PREFIX": "0",
            "KLLM_UPDATE_CHECK": "0",
        })
        models = [
            ("Qwen3.5", write_tiny_qwen35(os.path.join(tmp, "tiny-qwen35.gguf")), False),
            ("Llama-compatible", write_tiny_llama(os.path.join(tmp, "tiny-llama.gguf")), True),
        ]
        for label, model, check_plan in models:
            run_model(model, label, env, check_plan)
    return 0


if __name__ == "__main__":
    sys.exit(main())

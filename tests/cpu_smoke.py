#!/usr/bin/env python3
"""Run end-to-end CPU inference through the public API and production CLI."""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tiny_model import write_tiny_qwen35


def main():
    with tempfile.TemporaryDirectory(prefix="kepler-cpu-smoke-") as tmp:
        model = os.path.join(tmp, "tiny-qwen35.gguf")
        write_tiny_qwen35(model)
        env = os.environ.copy()
        env.update({
            "KLLM_CPU": "1",
            "KLLM_CHAT_PREFIX": "0",
            "KLLM_UPDATE_CHECK": "0",
        })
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
            raise SystemExit(
                f"CPU API inference timed out after 120s:\n{output}"
            )
        if (api.returncode != 0 or
                "cpu backend: passed (0 failures)" not in api.stdout):
            raise SystemExit(
                f"public C API CPU inference failed (exit={api.returncode}):\n"
                f"{api.stdout}"
            )
        print("Public C API CPU inference passed")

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
            raise SystemExit(f"CPU inference timed out after 120s:\n{output}")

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
                "CPU inference failed; expected JSON output with at least one "
                f"generated token (exit={proc.returncode}):\n{proc.stdout}"
            )
        print("CPU inference passed: generated "
              f"{result['gtok']} token(s) from synthetic GGUF")
    return 0


if __name__ == "__main__":
    sys.exit(main())

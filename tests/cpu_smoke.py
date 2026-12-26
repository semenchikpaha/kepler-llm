#!/usr/bin/env python3
"""Run end-to-end CPU inference through the public API, CLI, and HTTP server."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tiny_model import write_tiny_qwen35


def smoke_http_server(model, tmp, env):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    base = f"http://127.0.0.1:{port}"
    log_path = os.path.join(tmp, "serve.log")
    log = open(log_path, "wb")
    proc = None
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        proc = subprocess.Popen(
            [
                os.path.join(ROOT, "tools", "serve"),
                "--model", model, "--host", "127.0.0.1",
                "--port", str(port), "--ctx", "256",
            ],
            cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT,
        )

        deadline = time.monotonic() + 30
        version = None
        last_error = None
        while time.monotonic() < deadline and proc.poll() is None:
            try:
                with opener.open(f"{base}/api/version", timeout=1) as response:
                    version = json.loads(response.read().decode("utf-8"))
                break
            except (OSError, urllib.error.URLError, TimeoutError,
                    json.JSONDecodeError) as exc:
                last_error = exc
                time.sleep(0.1)
        if not isinstance(version, dict) or not version.get("version"):
            log.flush()
            with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                detail = f.read()[-2000:]
            raise SystemExit(
                f"HTTP server did not become ready: {last_error}\n{detail}"
            )

        request = urllib.request.Request(
            f"{base}/api/generate",
            data=b"{broken json",
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            opener.open(request, timeout=10)
            raise SystemExit("HTTP server accepted malformed JSON")
        except urllib.error.HTTPError as exc:
            if exc.code != 400:
                raise SystemExit(
                    f"malformed JSON returned HTTP {exc.code}, expected 400"
                )
            exc.close()
        print("HTTP server rejected malformed JSON with 400")

        request = urllib.request.Request(
            f"{base}/api/generate",
            data=json.dumps({
                "model": "tiny-qwen35",
                "prompt": "hi",
                "stream": False,
                "options": {"num_predict": 1},
            }).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            with opener.open(request, timeout=30) as response:
                generated = json.loads(response.read().decode("utf-8"))
        except (OSError, urllib.error.URLError, TimeoutError,
                json.JSONDecodeError) as exc:
            raise SystemExit(f"HTTP CPU generation failed: {exc}")
        if (not isinstance(generated, dict) or generated.get("done") is not True
                or generated.get("eval_count", 0) < 1
                or not isinstance(generated.get("response"), str)):
            raise SystemExit(
                f"HTTP CPU generation returned an invalid response: {generated!r}"
            )
        print("HTTP CPU inference passed: /api/generate produced "
              f"{generated['eval_count']} token(s)")

        request = urllib.request.Request(
            f"{base}/v1/chat/completions",
            data=json.dumps({
                "model": "tiny-qwen35",
                "messages": [{"role": "user", "content": "hi"}],
                "max_tokens": 1,
                "stream": False,
            }).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            with opener.open(request, timeout=30) as response:
                completion = json.loads(response.read().decode("utf-8"))
        except (OSError, urllib.error.URLError, TimeoutError,
                json.JSONDecodeError) as exc:
            raise SystemExit(f"OpenAI-compatible CPU inference failed: {exc}")
        choices = completion.get("choices") if isinstance(completion, dict) else None
        message = choices[0].get("message") if choices and isinstance(choices[0], dict) else None
        usage = completion.get("usage") if isinstance(completion, dict) else None
        if (not isinstance(message, dict) or
                not isinstance(message.get("content"), str) or
                not isinstance(usage, dict) or
                usage.get("completion_tokens", 0) < 1):
            raise SystemExit(
                "OpenAI-compatible CPU inference returned an invalid response: "
                f"{completion!r}"
            )
        print("HTTP CPU inference passed: /v1/chat/completions produced "
              f"{usage['completion_tokens']} token(s)")
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        log.close()


def main():
    with tempfile.TemporaryDirectory(prefix="kepler-cpu-smoke-") as tmp:
        model = os.path.join(tmp, "tiny-qwen35.gguf")
        write_tiny_qwen35(model)
        env = os.environ.copy()
        env.update({
            "KLLM_CPU": "1",
            "KLLM_CHAT_PREFIX": "0",
            "KLLM_UPDATE_CHECK": "0",
            "KEPLER_CONFIG": os.path.join(tmp, "kepler.conf"),
            "KLLM_CHAT_CONFIG": os.path.join(tmp, "chat.conf"),
            "KLLM_PREFIX_DIR": "off",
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
        smoke_http_server(model, tmp, env)
    return 0


if __name__ == "__main__":
    sys.exit(main())

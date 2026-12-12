#!/usr/bin/env python3
"""Auto-compaction in the interactive chat, without a terminal.

The chat keeps its KV state between turns, so the context grows until the
window is full. This drives a short conversation with a small ctx and a low
`compact_pct`, then checks that the old history was folded at least twice and
that no turn failed with "context full". The history mixes long Cyrillic turns
with short English ones and ends with `/save`, so the saved digest is also
checked for valid UTF-8: the digest cuts by bytes and must not split a letter.

Piped stdin makes the REPL use its plain (non-fullscreen) path, so no PTY is
needed. A model is required:

    python3 tests/test_chat_compact.py /path/model.gguf
"""
import json
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
failures = 0


def check(cond, what):
    global failures
    print(f"{what:<58} {'OK' if cond else 'FAIL'}")
    if not cond:
        failures += 1


def main():
    model = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("KLLM_MODEL")
    if not model or not os.path.exists(model):
        print("chat-compact-test: no KLLM_MODEL, skipped")
        return 0

    prompts = [
        "Name one color.", "Name one animal.", "Name one fruit.",
        "Name one city.", "Name one planet.", "Name one river.",
        # Long Cyrillic text: the digest cuts by bytes, so this exercises the
        # UTF-8 boundary adjustment. A naive cut would split a two-byte letter.
        "Опиши подробно, зачем в хозяйстве нужен молоток, "
        "отвёртка, пила и рубанок, и чем они отличаются друг от друга.",
        "Перечисли свойства хорошей кухонной ножовки и объясни, "
        "почему зубья должны быть закалены.",
        "Расскажи, как хранить инструменты зимой в неотапливаемом сарае, "
        "чтобы они не покрылись ржавчиной.",
        "Name one tree.", "Name one metal.", "Name one sport.",
        "Name one drink.", "Name one tool.", "Name one song.",
    ]
    saved = ""

    with tempfile.TemporaryDirectory(prefix="kepler-compact-") as td:
        saved = os.path.join(td, "saved.json")
        lines = "\n".join(prompts) + f"\n/save {saved}\n/exit\n"
        conf = os.path.join(td, "chat.conf")
        with open(conf, "w", encoding="utf-8") as f:
            f.write("ctx 256\n"
                    "compact on\n"
                    "compact_pct 50\n"
                    "n_predict 8\n"
                    "temp 0\n"
                    "stats off\n")
        env = dict(os.environ)
        env["KLLM_CHAT_CONFIG"] = conf
        env["KLLM_CHAT_SYS_CONFIG"] = os.path.join(td, "missing.conf")
        try:
            proc = subprocess.run(
                [os.path.join(ROOT, "tools", "chat"), "--repl", "-m", model],
                input=lines, text=True, capture_output=True,
                cwd=ROOT, env=env, timeout=240)
        except subprocess.TimeoutExpired:
            print("chat-compact-test: timed out")
            return 1

        # The saved transcript must still be valid UTF-8: the digest and the
        # tool budget cut by bytes, and a cut inside a two-byte letter would
        # produce a half-character after the first compaction.
        raw = b""
        try:
            with open(saved, "rb") as f:
                raw = f.read()
        except OSError as e:
            print(f"chat-compact-test: no save file: {e}")

    out = proc.stdout + proc.stderr
    folded = out.count("[context compacted:")
    skipped = out.count("[context compaction did not fit")
    check(proc.returncode == 0, f"exit code 0 (got {proc.returncode})")
    check(folded >= 2, f"at least two compactions (got {folded})")
    check(skipped <= folded, f"skips do not dominate (got {skipped} skipped)")
    check("context full" not in out, "no context-full failure")
    check("[context compacted:" in out, "compaction is reported")

    ok_utf8 = False
    digest = False
    if raw:
        try:
            txt = raw.decode("utf-8")
            msgs = json.loads(txt)["messages"]
            digest = any(m["role"] == "system" and
                         "compressed" in m["content"] for m in msgs)
            ok_utf8 = "\ufffd" not in txt
        except (UnicodeDecodeError, ValueError, KeyError):
            pass
    check(bool(raw), "the chat was saved")
    check(ok_utf8, "saved JSON is valid UTF-8")
    check(not folded or digest, "the folded digest is in the save")

    print(f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

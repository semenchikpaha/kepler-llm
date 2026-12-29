#if defined(_WIN32)
// POSIX-only integration harness (shell scripts, fd redirection, popen or
// POSIX temp/files); Windows coverage tracks docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_chat_oneshot: POSIX integration harness\n");
    return 0;
}
#else
// test_chat_oneshot.c — one-shot --format json / --quiet / stdin-as-context
// against the real chat binary: skips model tests if KLLM_TEST_MODEL is unset.
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <limits.h>
#include "kl_platform.h"
#include "test_util.h"

static int fails;
static void ok(int cond, const char *what) {
    printf("%-58s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wunused-result"
#endif
static char *run_capture(const char *cmd, int *rc, const char *redir) {
    char tmp[] = "/tmp/k1s-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return NULL;
    close(fd);
    char full[5000];
    snprintf(full, sizeof full, "%s >%s %s", cmd, tmp, redir);
    int r = system(full);
    *rc = test_wait_exit(r);
    FILE *f = fopen(tmp, "r");
    char *buf = NULL;
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = malloc((size_t)n + 1);
        if (buf && n > 0) fread(buf, 1, (size_t)n, f);
        if (buf) buf[n > 0 ? n : 0] = 0;
        fclose(f);
    }
    unlink(tmp);
    return buf;
}

static char *run(const char *cmd, int *rc) {
    return run_capture(cmd, rc, "2>/dev/null");
}

static char *run_both(const char *cmd, int *rc) {
    return run_capture(cmd, rc, "2>&1");
}

int main(void) {
    // The checks below match English UI strings; keep the child chat in English
    // regardless of the developer's locale (the locale default is tested in
    // test_chat_config).
    kl_env_set("LC_ALL", "C");
    const char *chat = getenv("KLLM_CHAT_BIN");
    if (!chat) chat = "./tools/chat";
    // A few checks run the binary from another directory, so resolve it now.
    static char chat_abs[4096];
    if (kl_path_real(chat, chat_abs, sizeof chat_abs) == 0) chat = chat_abs;
    const char *model = getenv("KLLM_TEST_MODEL");

    // Argument validation needs no model at all: these exit before loading.
    int rc = 0;
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "%s -m /nonexistent.gguf -p hi --mic --format json", chat);
    char *out = run(cmd, &rc);
    ok(out && strstr(out, "\"type\":\"response\"") && strstr(out, "\"exit_code\":1") &&
       strstr(out, "\"error\":\"--format json works only") &&
       strstr(out, "\"spoken_answer\":\"\"") && strstr(out, "\"actions\":[]"),
       "bad flags still emit a JSON error with empty result envelope");
    free(out);

    snprintf(cmd, sizeof cmd, "%s -m /nonexistent.gguf -p hi --format bogus", chat);
    out = run(cmd, &rc);
    ok(rc != 0, "unknown --format name is rejected");
    free(out);

    snprintf(cmd, sizeof cmd, "%s -m /nonexistent.gguf -p hi --policy 'write_file /etc/* maybe'",
             chat);
    out = run(cmd, &rc);
    ok(rc != 0, "invalid --policy spec is rejected");
    free(out);

    snprintf(cmd, sizeof cmd, "%s -m /nonexistent.gguf -p hi --format json", chat);
    out = run(cmd, &rc);
    ok(out && strstr(out, "\"type\":\"response\"") && strstr(out, "\"exit_code\":1") &&
       strstr(out, "\"error\":") && strstr(out, "\"spoken_answer\":\"\"") &&
       strstr(out, "\"actions\":[]"),
       "a model-load failure is reported inside the JSON document");
    free(out);

    snprintf(cmd, sizeof cmd,
             "%s -m /nonexistent.gguf -p hi --mode agent --format json", chat);
    out = run(cmd, &rc);
    ok(rc != 0 && out && strstr(out, "\"type\":\"response\"") &&
       strstr(out, "\"exit_code\":1") && strstr(out, "\"error\":"),
       "headless --mode agent still emits a model-load JSON error");
    free(out);

    snprintf(cmd, sizeof cmd, "sh -c '%s --hands-free --mic 2>&1'", chat);
    out = run(cmd, &rc);
    ok(rc != 0 && out && strstr(out, "--hands-free starts the interactive loop"),
       "--hands-free rejects one-shot/mic combinations before model load");
    free(out);
    snprintf(cmd, sizeof cmd, "sh -c '%s --hands-free --wake-word Kepler -p hi 2>&1'", chat);
    out = run(cmd, &rc);
    ok(rc != 0 && out && strstr(out, "--hands-free starts the interactive loop"),
       "--hands-free --wake-word rejects -p before model load");
    free(out);

    // `/models` and the non-TTY `/model` list do not need a real model: a tiny
    // fake gateway supplies /v1/models, and the REPL only prints the list.
    {
        char *dir = test_mkdtemp("kllm-models");
        if (dir) {
            char script[512], portfile[512], pidfile[512], conf[512], ofmdir[512], pycmd[4096];
            snprintf(script, sizeof script, "%s/gw.py", dir);
            snprintf(portfile, sizeof portfile, "%s/port", dir);
            snprintf(pidfile, sizeof pidfile, "%s/pid", dir);
            snprintf(conf, sizeof conf, "%s/chat.conf", dir);
            snprintf(ofmdir, sizeof ofmdir, "%s/ofm", dir);
            kl_dir_create_p(ofmdir, 0700, NULL, 0);
            FILE *sf = fopen(script, "w");
            if (sf) {
                fputs("import http.server,json,sys\n"
                      "p=sys.argv[1]\n"
                      "class H(http.server.BaseHTTPRequestHandler):\n"
                      " def do_GET(self):\n"
                      "  if self.path.endswith('/models'):\n"
                      "   b=json.dumps({'data':[{'id':'test-a'},{'id':'test-b'},{'id':'combo:test'}]}).encode()\n"
                      "   self.send_response(200);self.send_header('Content-Type','application/json')\n"
                      "   self.send_header('Content-Length',str(len(b)));self.end_headers();self.wfile.write(b)\n"
                      "  else:\n"
                      "   self.send_response(404);self.end_headers()\n"
                      " def log_message(self,*a): pass\n"
                      "s=http.server.HTTPServer(('127.0.0.1',0),H)\n"
                      "open(p,'w').write(str(s.server_address[1]))\n"
                      "s.serve_forever()\n", sf);
                fclose(sf);
                snprintf(pycmd, sizeof pycmd, "python3 %s %s >/dev/null 2>&1 & echo $! > %s",
                         script, portfile, pidfile);
                system(pycmd);
                int port = 0;
                for (int i = 0; i < 200 && !port; i++) {
                    FILE *pf = fopen(portfile, "r");
                    if (pf) {
                        if (fscanf(pf, "%d", &port) != 1) port = 0;
                        fclose(pf);
                    }
                    if (!port) {
                        struct timespec ts = { 0, 50000000L };
                        nanosleep(&ts, NULL);
                    }
                }
                if (port > 0) {
                    snprintf(cmd, sizeof cmd,
                             "printf '/help\\n/models\\n/model\\n/exit\\n' | "
                             "HOME=%s XDG_CONFIG_HOME=%s/cfg XDG_DATA_HOME=%s/data "
                             "OFM_DATA=%s KLLM_CHAT_CONFIG=%s "
                             "KEPLER_CLOUD_URL=http://127.0.0.1:%d/v1 KEPLER_CLOUD_KEY=test "
                             "%s -m cloud://test-a --repl --no-stats 2>/dev/null",
                             dir, dir, dir, ofmdir, conf, port, chat);
                    out = run(cmd, &rc);
                    ok(rc == 0 && out &&
                       strstr(out, "list local, cloud and engine models") &&
                       strstr(out, "[models] current: cloud://test-a") &&
                       strstr(out, "cloud://test-b") &&
                       strstr(out, "OFM") &&
                       !strstr(out, "combo:test"),
                       "/models lists OFM models and hides combo recipes");
                    const char *first = out ? strstr(out, "[models] current: cloud://test-a") : NULL;
                    const char *second = first ? strstr(first + 1, "[models] current: cloud://test-a") : NULL;
                    ok(second != NULL, "/model without a TTY prints the same grouped list");
                    free(out);
                } else {
                    ok(0, "/models fake gateway started");
                }
                FILE *pf = fopen(pidfile, "r");
                int pid = 0;
                if (pf) { if (fscanf(pf, "%d", &pid) != 1) pid = 0; fclose(pf); }
                if (pid > 0) {
                    char kc[64];
                    snprintf(kc, sizeof kc, "kill %d 2>/dev/null", pid);
                    system(kc);
                }
            } else {
                ok(0, "/models fake gateway script written");
            }
            unlink(script); unlink(portfile); unlink(pidfile); unlink(conf);
            char rb[600];
            snprintf(rb, sizeof rb, "rm -rf %s", dir);
            system(rb);
            free(dir);
        }
    }

    // A tiny fake engine at /props, /tokenize and /completion lets the real
    // chat binary exercise the agent turn loop with no model: an empty answer
    // must fail loudly, and the agent system prompt must steer live facts to
    // web_search before any generation happens.
    {
        char *dir = test_mkdtemp("kllm-agentfake");
        if (dir) {
            char script[512], portfile[512], pidfile[512], reqlog[512], conf[512];
            snprintf(script, sizeof script, "%s/eng.py", dir);
            snprintf(portfile, sizeof portfile, "%s/port", dir);
            snprintf(pidfile, sizeof pidfile, "%s/pid", dir);
            snprintf(reqlog, sizeof reqlog, "%s/req.log", dir);
            snprintf(conf, sizeof conf, "%s/chat.conf", dir);
            FILE *sf = fopen(script, "w");
            if (sf) {
                fputs("import http.server,json,sys\n"
                      "portfile, reqlog, mode = sys.argv[1], sys.argv[2], sys.argv[3]\n"
                      "class H(http.server.BaseHTTPRequestHandler):\n"
                      " def _j(self,obj):\n"
                      "  b=json.dumps(obj).encode()\n"
                      "  self.send_response(200);self.send_header('Content-Type','application/json')\n"
                      "  self.send_header('Content-Length',str(len(b)));self.end_headers();self.wfile.write(b)\n"
                      " def do_GET(self):\n"
                      "  if self.path.startswith('/props'):\n"
                      "   self._j({'n_ctx':16384,'model_path':'/fake/model.gguf'})\n"
                      "  else:\n"
                      "   self.send_response(404);self.end_headers()\n"
                      " def do_POST(self):\n"
                      "  n=int(self.headers.get('Content-Length','0') or 0)\n"
                      "  body=self.rfile.read(n) if n else b''\n"
                      "  try: open(reqlog,'ab').write(body+b'\\n')\n"
                      "  except Exception: pass\n"
                      "  if self.path.startswith('/tokenize'):\n"
                      "   try: txt=json.loads(body or b'{}').get('content','')\n"
                      "   except Exception: txt=''\n"
                      "   cnt=max(1,(len(txt)+3)//4); self._j({'tokens':list(range(cnt))})\n"
                      "  elif self.path.startswith('/completion'):\n"
                      "   self.send_response(200)\n"
                      "   self.send_header('Content-Type','text/event-stream');self.end_headers()\n"
                      "   if mode=='empty':\n"
                      "    evs=[{'content':'','stop':True,'tokens_predicted':0,'tokens_evaluated':10}]\n"
                      "   elif mode=='subagents':\n"
                      "    if b'run two agents' in body and not getattr(H,'sent',0):\n"
                      "     H.sent=1\n"
                      "     content='<tool_call>\\n<function=run_subagent>\\n<parameter=prompt>Alpha task</parameter>\\n</function>\\n</tool_call>\\n<tool_call>\\n<function=run_subagent>\\n<parameter=prompt>Beta task</parameter>\\n</function>\\n</tool_call>'\n"
                      "    else:\n"
                      "     content='both subagents done'\n"
                      "    evs=[{'content':content,'stop':True,'tokens_predicted':1,'tokens_evaluated':10}]\n"
                      "   else:\n"
                      "    evs=[{'content':'ok','stop':True,'tokens_predicted':1,'tokens_evaluated':10}]\n"
                      "   for ev in evs:\n"
                      "    self.wfile.write(('data: '+json.dumps(ev,ensure_ascii=False)+'\\n\\n').encode())\n"
                      "   self.wfile.write(b'data: [DONE]\\n\\n');self.wfile.flush()\n"
                      "  else:\n"
                      "   self.send_response(404);self.end_headers()\n"
                      " def log_message(self,*a): pass\n"
                      "s=http.server.ThreadingHTTPServer(('127.0.0.1',0),H)\n"
                      "open(portfile,'w').write(str(s.server_address[1]))\n"
                      "s.serve_forever()\n", sf);
                fclose(sf);
                char pycmd[4096];
                snprintf(pycmd, sizeof pycmd,
                         "python3 %s %s %s empty >/dev/null 2>&1 & echo $! > %s",
                         script, portfile, reqlog, pidfile);
                system(pycmd);
                int port = 0;
                for (int i = 0; i < 200 && !port; i++) {
                    FILE *pf = fopen(portfile, "r");
                    if (pf) {
                        if (fscanf(pf, "%d", &port) != 1) port = 0;
                        fclose(pf);
                    }
                    if (!port) {
                        struct timespec ts = { 0, 50000000L };
                        nanosleep(&ts, NULL);
                    }
                }
                if (port > 0) {
                    snprintf(cmd, sizeof cmd,
                             "LC_ALL=C KLLM_CHAT_CONFIG=%s KLLM_CHAT_SYS_CONFIG=/dev/null "
                             "KLLM_CHAT_PREFIX=0 KLLM_CHAT_ENGINE=1 "
                             "XDG_DATA_HOME=%s/data XDG_CACHE_HOME=%s/cache "
                             "XDG_STATE_HOME=%s/state "
                             "%s -m llama://127.0.0.1:%d --mode agent --no-stats "
                             "-p 'weather today?' --format json 2>/dev/null",
                             conf, dir, dir, dir, chat, port);
                    out = run(cmd, &rc);
                    ok(rc != 0 && out && strstr(out, "\"exit_code\":1") &&
                       strstr(out, "\"error\":\"empty model answer\""),
                       "agent: empty model answer fails loudly in JSON");
                    free(out);
                    // The agent system block reached the engine before the
                    // empty answer: it must steer live facts to web_search.
                    char rbuf[65536] = "";
                    FILE *rf = fopen(reqlog, "rb");
                    size_t rn = rf ? fread(rbuf, 1, sizeof rbuf - 1, rf) : 0;
                    if (rf) fclose(rf);
                    rbuf[rn] = 0;
                    ok(rn > 0 && strstr(rbuf, "live facts") &&
                       strstr(rbuf, "web_search") &&
                       strstr(rbuf, "never claim you lack internet access"),
                       "agent: system prompt steers live facts to web_search");
                    ok(rn > 0 && strstr(rbuf, "view_camera") &&
                       strstr(rbuf, "text-only") &&
                       strstr(rbuf, "view_image") &&
                       strstr(rbuf, "listen_mic") &&
                       strstr(rbuf, "2 GB VRAM") &&
                       strstr(rbuf, "ask before recording") &&
                       strstr(rbuf, "not authorization"),
                       "agent: prompt steers camera/mic, privacy and limits");
                } else {
                    ok(0, "agent fake engine started");
                }
                FILE *pf = fopen(pidfile, "r");
                int pid = 0;
                if (pf) { if (fscanf(pf, "%d", &pid) != 1) pid = 0; fclose(pf); }
                if (pid > 0) {
                    char kc[64];
                    snprintf(kc, sizeof kc, "kill %d 2>/dev/null", pid);
                    system(kc);
                }

                // Parallel subagents: one model round emits two run_subagent
                // calls. The fake child scripts wait for each other before
                // reporting, so both must run at the same time.
                char subchat[512], padir[512], plog[512], sscript[4096];
                snprintf(subchat, sizeof subchat, "%s/subchat.sh", dir);
                snprintf(padir, sizeof padir, "%s/pair", dir);
                snprintf(plog, sizeof plog, "%s/pair.log", dir);
                snprintf(sscript, sizeof sscript,
                         "#!/bin/sh\n"
                         "last=\"\"\n"
                         "for a in \"$@\"; do last=\"$a\"; done\n"
                         "mkdir -p '%s/run'\n"
                         "touch \"%s/run/$$\"\n"
                         "paired=0; i=0\n"
                         "while [ $i -lt 240 ]; do\n"
                         "  n=$(ls '%s/run' | wc -l)\n"
                         "  if [ \"$n\" -ge 2 ]; then paired=1; break; fi\n"
                         "  sleep 0.05; i=$((i+1))\n"
                         "done\n"
                         "printf '%%s paired=%%s\\n' \"$last\" \"$paired\" >> '%s'\n"
                         "case \"$last\" in *Alpha*) ans='Alpha report';; *) ans='Beta report';; esac\n"
                         "printf '{\"type\":\"response\",\"answer\":\"%%s\",\"ptok\":1,"
                         "\"gtok\":1,\"error\":null,\"exit_code\":0}\\n' \"$ans\"\n",
                         padir, padir, padir, plog);
                FILE *scf = fopen(subchat, "w");
                int scf_ok = scf && fputs(sscript, scf) != EOF;
                if (scf) fclose(scf);
                chmod(subchat, 0755);
                unlink(plog);
                unlink(portfile);
                char pycmd2[4096];
                snprintf(pycmd2, sizeof pycmd2,
                         "python3 %s %s %s subagents >/dev/null 2>&1 & echo $! > %s",
                         script, portfile, reqlog, pidfile);
                system(pycmd2);
                int port2 = 0;
                for (int i = 0; i < 200 && !port2; i++) {
                    FILE *pf2 = fopen(portfile, "r");
                    if (pf2) {
                        if (fscanf(pf2, "%d", &port2) != 1) port2 = 0;
                        fclose(pf2);
                    }
                    if (!port2) {
                        struct timespec ts = { 0, 50000000L };
                        nanosleep(&ts, NULL);
                    }
                }
                if (port2 > 0 && scf_ok) {
                    snprintf(cmd, sizeof cmd,
                             "LC_ALL=C KLLM_CHAT_CONFIG=%s KLLM_CHAT_SYS_CONFIG=/dev/null "
                             "KLLM_CHAT_PREFIX=0 KLLM_CHAT_ENGINE=1 "
                             "XDG_DATA_HOME=%s/data XDG_CACHE_HOME=%s/cache "
                             "XDG_STATE_HOME=%s/state "
                             "KEPLER_QUEUE_DIR=%s/queue KLLM_CHAT_LOG_DIR=%s/sessions "
                             "KEPLER_CHAT_BIN=%s "
                             "%s -m llama://127.0.0.1:%d --mode agent --allow-tools "
                             "--no-stats -p 'run two agents' --format json 2>/dev/null",
                             conf, dir, dir, dir, dir, dir, subchat, chat, port2);
                    out = run(cmd, &rc);
                    int nactions = 0;
                    const char *aq = out;
                    while (aq && (aq = strstr(aq, "\"name\":\"run_subagent\"")) != NULL) {
                        nactions++;
                        aq += 10;
                    }
                    char plogbuf[8192] = "";
                    FILE *plf = fopen(plog, "rb");
                    size_t pln = plf ? fread(plogbuf, 1, sizeof plogbuf - 1, plf) : 0;
                    if (plf) fclose(plf);
                    plogbuf[pln] = 0;
                    int pairs = 0;
                    const char *pq = plogbuf;
                    while ((pq = strstr(pq, "paired=1")) != NULL) {
                        pairs++;
                        pq += 8;
                    }
                    ok(rc == 0 && out && strstr(out, "both subagents done") &&
                       nactions == 2 && pairs == 2 &&
                       strstr(plogbuf, "Alpha task") &&
                       strstr(plogbuf, "Beta task"),
                       "agent: parallel run_subagent calls in one round overlap");
                    free(out);
                    FILE *pf2 = fopen(pidfile, "r");
                    int pid2 = 0;
                    if (pf2) { if (fscanf(pf2, "%d", &pid2) != 1) pid2 = 0; fclose(pf2); }
                    if (pid2 > 0) {
                        char kc[64];
                        snprintf(kc, sizeof kc, "kill %d 2>/dev/null", pid2);
                        system(kc);
                    }
                } else {
                    ok(0, "agent: fake subagents engine started");
                }
            } else {
                ok(0, "agent fake engine script written");
            }
            unlink(script); unlink(portfile); unlink(pidfile); unlink(reqlog); unlink(conf);
            char rb[600];
            snprintf(rb, sizeof rb, "rm -rf %s", dir);
            system(rb);
            free(dir);
        }
    }

    if (!model || !*model) {
        printf("test_chat_oneshot: no KLLM_TEST_MODEL, skipped model checks (%d failures)\n", fails);
        return fails ? 1 : 0;
    }

    snprintf(cmd, sizeof cmd, "%s -m %s --mode chat -p 'Reply with one word: ok' "
             "-n 4 --format json "
             "2>/dev/null | python3 -c 'import json,sys; d=json.load(sys.stdin); "
             "assert d[\"type\"]==\"response\" and d[\"exit_code\"]==0 and d[\"gtok\"]>0 and "
             "isinstance(d[\"answer\"],str); print(\"ok\")'", chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "ok"), "valid JSON document on stdout");

    snprintf(cmd, sizeof cmd, "printf 'CONTEXT potato\\\\n' | %s -m %s --mode chat "
             "-p 'What word is in the file?' -n 16 --quiet 2>/dev/null", chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "potato"), "piped stdin is context for -p; -q prints only the answer");
    free(out);

    // --file: missing path fails before generation and inside the JSON document.
    snprintf(cmd, sizeof cmd, "%s -m /nonexistent.gguf -p hi --file /tmp/no-such-kllm-file --format json", chat);
    out = run(cmd, &rc);
    ok(rc != 0 && out && strstr(out, "\"exit_code\":1") && strstr(out, "\"--file: cannot open"),
       "--file error is reported inside the JSON document");
    free(out);

    FILE *tf = fopen("/tmp/kllm-oneshot-context.txt", "w");
    if (tf) { fputs("The secret word is pineapple.\n", tf); fclose(tf); }
    snprintf(cmd, sizeof cmd, "%s -m %s --mode chat -p 'What is the secret word in the file?' "
             "--file /tmp/kllm-oneshot-context.txt -n 16 -q 2>/dev/null", chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "pineapple"),
       "--file context reaches the model; -q prints only the answer");
    free(out);
    unlink("/tmp/kllm-oneshot-context.txt");

    // Headless agent/plan turns: no REPL, but the same tool loop, policy and
    // JSON document. Greedy decoding keeps the model's tool choice repeatable.
    char hconf[] = "/tmp/kllm-headless-c-XXXXXX";
    int hfd = mkstemp(hconf);
    if (hfd >= 0) close(hfd);
    const char *hsys = "/tmp/kllm-headless-no-sys.conf";
    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-ok /tmp/kllm-headless-agent.jsonl && "
             "KLLM_CHAT_CONFIG=%s "
             "KLLM_CHAT_SYS_CONFIG=%s %s -m %s --ctx 8192 --mode agent "
             "--allow-tools --greedy --seed 1 -n 128 --no-stats "
             "--session-journal /tmp/kllm-headless-agent.jsonl "
             "-p 'Call the tool run_command with "
             "{\"command\":\"touch /tmp/kllm-headless-ok\"}. Then reply done.' "
             "--format json", hconf, hsys, chat, model);
    out = run(cmd, &rc);
    {
        size_t n = out ? strlen(out) : 0;
        int one = out && out[0] == '{' && strstr(out, "\"type\":\"response\"") &&
                  strstr(out, "\"exit_code\":0") && strstr(out, "\"error\":null") &&
                  strstr(out, "\"spoken_answer\":") &&
                  strstr(out, "\"actions\":[{\"name\":\"run_command\"") &&
                  n > 1 && out[n - 1] == '\n' && strchr(out, '\n') == out + n - 1;
        ok(rc == 0 && one && access("/tmp/kllm-headless-ok", F_OK) == 0,
           "headless agent runs a tool and prints only JSON on stdout");
        char jbuf[16384] = "";
        FILE *jf = fopen("/tmp/kllm-headless-agent.jsonl", "rb");
        size_t jn = jf ? fread(jbuf, 1, sizeof jbuf - 1, jf) : 0;
        if (jf) fclose(jf);
        jbuf[jn] = 0;
        ok(jn > 0 && strstr(jbuf, "\"role\":\"user\"") &&
           strstr(jbuf, "\"role\":\"tool\"") &&
           strstr(jbuf, "\"role\":\"assistant\""),
           "--session-journal records the full headless child turn");
    }
    free(out);
    unlink("/tmp/kllm-headless-ok");
    unlink("/tmp/kllm-headless-agent.jsonl");

    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-deny && KLLM_CHAT_CONFIG=%s "
             "KLLM_CHAT_SYS_CONFIG=%s %s -m %s --ctx 8192 --mode agent "
             "--greedy --seed 1 -n 128 --no-stats -p 'Call the tool run_command "
             "with {\"command\":\"touch /tmp/kllm-headless-deny\"}. "
             "Then reply done.'", hconf, hsys, chat, model);
    out = run_both(cmd, &rc);
    ok(rc == 0 && out && access("/tmp/kllm-headless-deny", F_OK) != 0 &&
       strstr(out, "needs approval and there is no TTY") &&
       strstr(out, "(denied)") &&
       !strstr(out, "needs the interactive REPL"),
       "headless agent denies ask-level tools without a TTY");
    free(out);
    unlink("/tmp/kllm-headless-deny");

    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-pol-ok && KLLM_CHAT_CONFIG=%s "
             "KLLM_CHAT_SYS_CONFIG=%s %s -m %s --ctx 8192 --mode agent "
             "--greedy --seed 1 -n 128 --no-stats "
             "--policy 'run_command * allow' -p 'Call the tool run_command with "
             "{\"command\":\"touch /tmp/kllm-headless-pol-ok\"}. "
             "Then reply done.' --format json", hconf, hsys, chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "\"exit_code\":0") &&
       access("/tmp/kllm-headless-pol-ok", F_OK) == 0,
       "headless --policy allow runs an ask-level tool without --allow-tools");
    free(out);
    unlink("/tmp/kllm-headless-pol-ok");

    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-pol-no && KLLM_CHAT_CONFIG=%s "
             "KLLM_CHAT_SYS_CONFIG=%s %s -m %s --ctx 8192 --mode agent "
             "--allow-tools --greedy --seed 1 -n 128 --no-stats "
             "--policy 'run_command * deny' -p 'Call the tool run_command with "
             "{\"command\":\"touch /tmp/kllm-headless-pol-no\"}. "
             "Then reply done.'", hconf, hsys, chat, model);
    out = run_both(cmd, &rc);
    ok(rc == 0 && out && access("/tmp/kllm-headless-pol-no", F_OK) != 0 &&
       strstr(out, "blocked by permission policy"),
       "headless policy deny blocks the call even with --allow-tools");
    free(out);
    unlink("/tmp/kllm-headless-pol-no");

    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-plan && KLLM_CHAT_CONFIG=%s "
             "KLLM_CHAT_SYS_CONFIG=%s %s -m %s --ctx 8192 --mode plan "
             "--greedy --seed 1 -n 128 --no-stats -p 'Call the tool write_file "
             "with {\"path\":\"/tmp/kllm-headless-plan\",\"content\":\"hi\"}. "
             "Then reply done.'", hconf, hsys, chat, model);
    out = run_both(cmd, &rc);
    ok(rc == 0 && out && access("/tmp/kllm-headless-plan", F_OK) != 0,
       "headless plan mode cannot write files");
    free(out);
    unlink("/tmp/kllm-headless-plan");

    snprintf(cmd, sizeof cmd,
             "rm -f /tmp/kllm-headless-pipe && printf 'Call the tool "
             "run_command with {\"command\":\"touch /tmp/kllm-headless-pipe\"}. "
             "Then reply done.' | KLLM_CHAT_CONFIG=%s KLLM_CHAT_SYS_CONFIG=%s "
             "%s -m %s --ctx 8192 --mode agent --allow-tools --greedy "
             "--seed 1 -n 128 --no-stats --quiet", hconf, hsys, chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && access("/tmp/kllm-headless-pipe", F_OK) == 0 &&
       (strstr(out, "done") || strstr(out, "Done")) &&
       !strstr(out, "run_command("),
       "piped stdin runs a headless agent turn; --quiet prints only the answer");
    free(out);
    unlink("/tmp/kllm-headless-pipe");
    if (hfd >= 0) unlink(hconf);

    // Policy reaches the tool loop without touching chat.conf: an allow rule
    // runs the call with no TTY prompt, a deny rule blocks it.
    kl_dir_create_p("/tmp/kllm-pol-agent", 0755, NULL, 0);
    snprintf(cmd, sizeof cmd,
             "cd /tmp/kllm-pol-agent && printf 'Run the shell command echo hi "
             "using run_command, then answer briefly.\\n/exit\\n' | "
             "%s -m %s --ctx 8192 --repl --mode agent -n 200 --no-stats "
             "--policy 'run_command * allow' 2>/dev/null", chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "run_command") && strstr(out, "\xe2\x9c\x93 ok"),
       "--policy allow runs a tool call with no approval prompt");
    free(out);

    snprintf(cmd, sizeof cmd,
             "cd /tmp/kllm-pol-agent && printf 'Run the shell command echo hi "
             "using run_command, then answer briefly.\\n/exit\\n' | "
             "%s -m %s --ctx 8192 --repl --mode agent --auto -n 200 --no-stats "
             "--policy 'run_command * deny' 2>/dev/null", chat, model);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "blocked by permission policy") &&
       strstr(out, "(denied)"),
       "--policy deny blocks the call even with --auto");
    free(out);
    rmdir("/tmp/kllm-pol-agent");

    // REPL `/policy`: add, list and clear, all persisted into a temp config.
    char pconf[] = "/tmp/kllm-pol-XXXXXX";
    int pfd = mkstemp(pconf);
    if (pfd >= 0) {
        close(pfd);
        unlink(pconf);   // chat creates it with 0600 on save
        snprintf(cmd, sizeof cmd,
                 "printf '/policy write_file /etc/* deny\\n/policy\\n"
                 "/policy bogus x y\\n/policy clear\\n/policy\\n/exit\\n' | "
                 "KLLM_CHAT_CONFIG=%s %s -m %s --ctx 512 --repl -n 2 --no-stats 2>/dev/null",
                 pconf, chat, model);
        out = run(cmd, &rc);
        ok(rc == 0 && out && strstr(out, "policy added: write_file /etc/* deny") &&
           strstr(out, "[deny write_file /etc/*]") &&
           strstr(out, "usage: /policy") &&
           strstr(out, "policy cleared") &&
           strstr(out, "[policy: none"),
           "REPL /policy adds, lists, rejects and clears rules");
        free(out);
        FILE *pf = fopen(pconf, "r");
        int leftover = 0;
        if (pf) {
            char line[512];
            while (fgets(line, sizeof line, pf))
                if (!strncmp(line, "policy ", 7)) leftover = 1;
            fclose(pf);
        }
        ok(!leftover, "/policy clear removes the rules from chat.conf");
        unlink(pconf);
    }

    // In-process engine reload: /ctx reloads the model without re-execing
    // (the startup banner appears once), and a failed /model keeps the old
    // engine alive and answering.
    char rconf[] = "/tmp/kllm-rel-XXXXXX";
    int rfd = mkstemp(rconf);
    if (rfd >= 0) {
        close(rfd);
        unlink(rconf);
        snprintf(cmd, sizeof cmd,
                 "printf 'Reply with one word: alpha\\n/ctx 512\\n"
                 "/model /tmp/kllm-no-such-model.gguf\\n"
                 "Reply with one word: gamma\\n/exit\\n' | "
                 "KLLM_CHAT_CONFIG=%s %s -m %s --ctx 1024 --repl --mode chat "
                 "-n 16 --no-stats 2>/dev/null",
                 rconf, chat, model);
        out = run(cmd, &rc);
        int banners = 0;
        if (out)
            for (const char *p = out; (p = strstr(p, "kepler-llm chat")) != NULL; p++)
                banners++;
        ok(rc == 0 && out && banners == 1 &&
           (strstr(out, "reloaded") || strstr(out, "перезапущено")) &&
           (strstr(out, "kept the previous model") ||
            strstr(out, "оставлена прежняя модель")),
           "/ctx reloads in place; failed /model restores the old engine");
        free(out);
    }

    printf("\ntest_chat_oneshot: passed (%d failures)\n", fails);
    return fails ? 1 : 0;
}
#endif

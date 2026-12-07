// tools_call.c — see tools_call.h. Included by tools/serve.c, so it reuses
// that file's JSON reader (J, j_find_key, j_arr_next, j_str, j_raw_dup) and
// output buffer macros (BUF_S, json_escape_cat) instead of duplicating them.

void chat_tools_free(ChatTool *t, int n) {
    if (!t) return;
    for (int i = 0; i < n; i++) {
        free((void *)t[i].name);
        free((void *)t[i].description);
        free((void *)t[i].spec);
    }
    free(t);
}

static char *j_raw_dup(const J *v) {
    size_t n = (size_t)(v->end - v->s);
    char *r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, v->s, n);
    r[n] = 0;
    return r;
}

int chat_tools_from_json(void *jobj, const char *key, ChatTool **out, int *n) {
    *out = NULL;
    *n = 0;
    J arr;
    if (j_find_key((const J *)jobj, key, &arr)) return 0;
    if (j_peek(&arr) != '[') return -1;
    ChatTool *v = NULL;
    int nv = 0, cap = 0;
    J e;
    while (!j_arr_next(&arr, &e)) {
        char *type = NULL;
        j_get_str(&e, "type", &type);
        int is_fn = !type || !strcmp(type, "function");
        free(type);
        if (!is_fn) continue;
        J fn;
        if (j_find_key(&e, "function", &fn)) continue;
        char *name = NULL;
        j_get_str(&fn, "name", &name);
        if (!name) continue;
        ChatTool t = { name, NULL, NULL };
        char *d = NULL;
        if (!j_get_str(&fn, "description", &d)) t.description = d;
        J p;
        if (!j_find_key(&fn, "parameters", &p)) t.spec = j_raw_dup(&p);
        if (nv == cap) {
            cap = cap ? cap * 2 : 4;
            ChatTool *nv2 = realloc(v, sizeof(*v) * (size_t)cap);
            if (!nv2) { free((void *)t.name); free((void *)t.description); free((void *)t.spec); break; }
            v = nv2;
        }
        v[nv++] = t;
    }
    *out = v;
    *n = nv;
    return 0;
}

// Append `,"tool_calls":[{...}]` for parsed calls. Ids are call_0, call_1…
int oai_tool_calls_json(char **b, size_t *n, size_t *cap, const ChatToolCalls *tc) {
    for (int i = 0; i < tc->n; i++) {
        char idbuf[32];
        snprintf(idbuf, sizeof idbuf, "call_%d", i);
        BUF_S(*b, *n, *cap, i ? ",\n      {\"id\":\"" : ",\n      \"tool_calls\":[{\"id\":\"");
        BUF_S(*b, *n, *cap, idbuf);
        BUF_S(*b, *n, *cap, "\",\"type\":\"function\",\"function\":{\"name\":\"");
        json_escape_cat(b, n, cap, tc->v[i].name ? tc->v[i].name : "");
        BUF_S(*b, *n, *cap, "\",\"arguments\":\"");
        json_escape_cat(b, n, cap, tc->v[i].args ? tc->v[i].args : "{}");
        BUF_S(*b, *n, *cap, "\"}}");
    }
    if (tc->n > 0) BUF_S(*b, *n, *cap, "]");
    return 0;
}

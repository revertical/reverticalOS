/* A compact JavaScript engine and DOM-lite binding.  See js.h for the
 * supported subset.  The interpreter is a hand-written recursive descent
 * parser over a token stream, an AST allocated from the page arena, and a
 * tree-walking evaluator with exceptions, closures, promises and the ES2015+
 * syntax the browser needs.
 */

#include "js.h"
#include "html.h"
#include "ws.h"
#include "timer.h"
#include "string.h"
#include "recaptcha_js.h"
#include "serial.h"
#include "mem.h"

typedef long long i64;
typedef unsigned long long u64;

/* ------------------------------------------------------------------------- */
/*  Arena                                                                    */
/* ------------------------------------------------------------------------- */
/* The page arena is a list of kmalloc'd chunks.  It is freed as a whole by
   js_reset(), so there is no per-object free and no garbage collector. */
#define JS_CHUNK_MIN (1024u * 1024u)
#define JS_HEAP_MAX  (64u * 1024u * 1024u)

typedef struct JsChunk {
    struct JsChunk *next;
    u32 size;
    u32 used;
} JsChunk;

static JsChunk *js_chunks;
static JsChunk *js_chunk;
static u32 js_chunk_used;
static u32 js_chunk_total;
static int js_failed;
static char js_error[128];
static char js_page_url[192];

static const char *js_err(void)
{
    return js_error[0] ? js_error : "script error";
}

static void js_fail(const char *msg)
{
    if (js_failed)
        return;
    js_failed = 1;
    int n = 0;
    if (msg)
        while (msg[n] && n < (int)sizeof(js_error) - 1) {
            js_error[n] = msg[n];
            n++;
        }
    js_error[n] = 0;
}

static void js_arena_free(void)
{
    JsChunk *c = js_chunks;
    while (c) {
        JsChunk *n = c->next;
        kfree(c);
        c = n;
    }
    js_chunks = 0;
    js_chunk = 0;
    js_chunk_used = 0;
    js_chunk_total = 0;
}

static void *js_alloc(u32 n)
{
    n = (n + 15u) & ~15u;
    if (n == 0)
        n = 16;
    if (js_chunk && js_chunk->size - js_chunk_used >= n) {
        void *p = (u8 *)js_chunk + js_chunk_used;
        js_chunk_used += n;
        js_chunk->used = js_chunk_used;
        return p;
    }
    u32 want = n + sizeof(JsChunk) + 15u;
    if (want < JS_CHUNK_MIN + sizeof(JsChunk))
        want = JS_CHUNK_MIN + sizeof(JsChunk);
    if (js_chunk_total + want > JS_HEAP_MAX) {
        js_fail("script is out of memory");
        return 0;
    }
    JsChunk *c = (JsChunk *)kmalloc((size_t)want);
    if (!c) {
        js_fail("script is out of memory");
        return 0;
    }
    c->next = 0;
    c->size = want;
    c->used = 0;
    js_chunk_total += want;
    if (!js_chunks) {
        js_chunks = c;
    } else {
        JsChunk *t = js_chunks;
        while (t->next)
            t = t->next;
        t->next = c;
    }
    js_chunk = c;
    /* Keep the header at the front of the chunk; carve from after it. */
    u32 base = (u32)((sizeof(JsChunk) + 15u) & ~15u);
    js_chunk_used = base;
    void *p = (u8 *)c + js_chunk_used;
    js_chunk_used += n;
    c->used = js_chunk_used;
    return p;
}

static char *js_dup(const char *s)
{
    if (!s)
        s = "";
    int n = 0;
    while (s[n])
        n++;
    char *p = (char *)js_alloc((u32)n + 1);
    if (!p)
        return 0;
    for (int i = 0; i <= n; i++)
        p[i] = s[i];
    return p;
}

static char *js_dup_len(const char *s, int n)
{
    char *p = (char *)js_alloc((u32)n + 1);
    if (!p)
        return 0;
    for (int i = 0; i < n; i++)
        p[i] = s[i];
    p[n] = 0;
    return p;
}

/* ------------------------------------------------------------------------- */
/*  Values                                                                   */
/* ------------------------------------------------------------------------- */
typedef struct JsStr JsStr;
typedef struct JsObj JsObj;
typedef struct JsProp JsProp;
typedef struct JsEnv JsEnv;
typedef struct Node Node;

struct JsStr {
    int len;
    char s[1];
};

enum {
    JV_UNDEF = 0,
    JV_NULL,
    JV_BOOL,
    JV_NUM,
    JV_STR,
    JV_OBJ
};

typedef struct {
    u8 t;
    union {
        i64 n;
        int b;
        JsStr *s;
        JsObj *o;
    } u;
} JsVal;

enum {
    KJ_PLAIN = 1,
    KJ_ARRAY,
    KJ_NATIVE,
    KJ_FUNC,
    KJ_ELEMENT,
    KJ_WS,
    KJ_DOC,
    KJ_STYLE,
    KJ_CLASSLIST,
    KJ_DATASET,
    KJ_WINDOW,
    KJ_NATIVE2,
    KJ_ERROR,
    KJ_MAP,
    KJ_SET,
    KJ_PROMISE,
    KJ_REGEXP,
    KJ_DATE
};

/* Function object flags. */
enum { JF_ARROW = 1, JF_ASYNC = 2, JF_METHOD = 4, JF_BOUND = 8 };

typedef JsVal (*JsNative)(JsVal thisv, JsVal *args, int argc);
typedef JsVal (*JsNative2)(JsObj *self, JsVal thisv, JsVal *args, int argc);

struct JsProp {
    char *name;
    JsVal val;
    JsProp *next;
    u8 flags;
};

typedef struct JsReaction JsReaction;

struct JsObj {
    u8 kind;
    u8 flags;
    u16 tag;
    int arr_len;
    int arr_cap;
    int index;
    int state;
    JsNative native;
    JsNative2 native2;
    Node *fnode;
    JsEnv *env;
    JsProp *props;
    JsObj *proto;
    JsVal *arr;
    JsVal prim;
    JsVal prim2;
    JsObj *keys;
    JsObj *vals;
    void *ext;
};

static JsObj *proto_object, *proto_array, *proto_function, *proto_string, *proto_html_element;
static JsObj *proto_number, *proto_boolean, *proto_error, *proto_regexp;
static JsObj *proto_map, *proto_set, *proto_promise, *proto_date;

static JsVal v_undef(void) { JsVal v; v.t = JV_UNDEF; v.u.n = 0; return v; }
static JsVal v_null(void) { JsVal v; v.t = JV_NULL; v.u.n = 0; return v; }
static JsVal v_bool(int b) { JsVal v; v.t = JV_BOOL; v.u.n = 0; v.u.b = b ? 1 : 0; return v; }
static JsVal v_num(i64 n) { JsVal v; v.t = JV_NUM; v.u.n = n; return v; }
static JsVal v_obj(JsObj *o) { JsVal v; v.t = o ? JV_OBJ : JV_NULL; v.u.o = o; return v; }

static JsStr *make_jstr(const char *s, int n)
{
    JsStr *r = (JsStr *)js_alloc((u32)sizeof(JsStr) + (u32)n + 1);
    if (!r)
        return 0;
    r->len = n;
    for (int i = 0; i < n; i++)
        r->s[i] = s[i];
    r->s[n] = 0;
    return r;
}

static JsVal v_str(const char *s)
{
    if (!s)
        s = "";
    int n = 0;
    while (s[n])
        n++;
    JsStr *r = make_jstr(s, n);
    JsVal v;
    v.t = JV_STR;
    v.u.s = r;
    return v;
}

static JsVal v_str_len(const char *s, int n)
{
    JsStr *r = make_jstr(s, n);
    JsVal v;
    v.t = JV_STR;
    v.u.s = r;
    return v;
}

static JsObj *mk_obj(int kind)
{
    JsObj *o = (JsObj *)js_alloc(sizeof(JsObj));
    if (!o)
        return 0;
    memset(o, 0, sizeof(*o));
    o->kind = (u8)kind;
    o->index = -1;
    o->prim = v_undef();
    o->prim2 = v_undef();
    switch (kind) {
    case KJ_ARRAY: o->proto = proto_array; break;
    case KJ_FUNC: case KJ_NATIVE: case KJ_NATIVE2: o->proto = proto_function; break;
    case KJ_ERROR: o->proto = proto_error; break;
    case KJ_MAP: o->proto = proto_map; break;
    case KJ_SET: o->proto = proto_set; break;
    case KJ_PROMISE: o->proto = proto_promise; break;
    case KJ_REGEXP: o->proto = proto_regexp; break;
    case KJ_DATE: o->proto = proto_date; break;
    case KJ_ELEMENT: case KJ_DOC: case KJ_WINDOW: case KJ_STYLE:
    case KJ_CLASSLIST: case KJ_DATASET: case KJ_WS:
        o->proto = 0; break;
    default: o->proto = proto_object; break;
    }
    return o;
}

static JsProp *find_prop(JsObj *o, const char *name)
{
    if (!o || !name)
        return 0;
    for (JsProp *p = o->props; p; p = p->next)
        if (strcmp(p->name, name) == 0)
            return p;
    return 0;
}

static JsVal get_prop(JsVal obj, const char *name);
static void set_prop(JsVal obj, const char *name, JsVal val);
static JsVal get_index(JsVal obj, i64 idx);
static void set_index(JsVal obj, i64 idx, JsVal val);
static JsVal get_member(JsVal obj, JsVal key);
static void set_member(JsVal obj, JsVal key, JsVal val);
static JsVal call_value(JsVal fn, JsVal thisv, JsVal *args, int argc);
static JsVal construct_value(JsVal fn, JsVal *args, int argc);
static void js_throw_error(const char *name, const char *msg);
static int js_truthy(JsVal v);
static i64 to_num(JsVal v);
static JsVal to_strv(JsVal v);
static void js_drain_microtasks(void);
static JsVal mk_native(const char *name, JsNative fn);
static JsVal arg(JsVal *args, int argc, int i);
static char *i64_text(i64 v, char *buf);
static int truthy(JsVal v);
static void js_after_append(int node);

static JsProp *raw_prop(JsObj *o, const char *name, int create)
{
    if (!o || !name)
        return 0;
    JsProp *p = find_prop(o, name);
    if (p || !create)
        return p;
    p = (JsProp *)js_alloc(sizeof(JsProp));
    if (!p)
        return 0;
    p->name = js_dup(name);
    p->val = v_undef();
    p->flags = 1;
    p->next = 0;
    if (!o->props) o->props = p;
    else {
        JsProp *tail = o->props;
        while (tail->next) tail = tail->next;
        tail->next = p;
    }
    return p;
}

static void raw_set(JsObj *o, const char *name, JsVal val)
{
    JsProp *p = raw_prop(o, name, 1);
    if (p)
        p->val = val;
}

static JsVal raw_get(JsObj *o, const char *name)
{
    JsProp *p = find_prop(o, name);
    return p ? p->val : v_undef();
}

/* ------------------------------------------------------------------------- */
/*  Environments                                                             */
/* ------------------------------------------------------------------------- */
typedef struct JsBinding {
    char *name;
    JsVal val;
    struct JsBinding *next;
    u8 flags;
} JsBinding;

struct JsEnv {
    JsBinding *vars;
    JsEnv *parent;
    u8 is_func;
};

static JsEnv *env_new(JsEnv *parent)
{
    JsEnv *e = (JsEnv *)js_alloc(sizeof(JsEnv));
    if (!e)
        return 0;
    e->vars = 0;
    e->parent = parent;
    e->is_func = 0;
    return e;
}

static void env_define(JsEnv *e, const char *name, JsVal val)
{
    if (!e || !name || !name[0])
        return;
    for (JsBinding *b = e->vars; b; b = b->next)
        if (strcmp(b->name, name) == 0) {
            b->val = val;
            return;
        }
    JsBinding *b = (JsBinding *)js_alloc(sizeof(JsBinding));
    if (!b)
        return;
    b->name = js_dup(name);
    b->val = val;
    b->next = e->vars;
    b->flags = 0;
    e->vars = b;
}

static JsBinding *env_lookup(JsEnv *e, const char *name)
{
    for (; e; e = e->parent)
        for (JsBinding *b = e->vars; b; b = b->next)
            if (strcmp(b->name, name) == 0)
                return b;
    return 0;
}

static JsVal env_get(JsEnv *e, const char *name)
{
    JsBinding *b = env_lookup(e, name);
    return b ? b->val : v_undef();
}

static void env_set(JsEnv *e, const char *name, JsVal val)
{
    JsBinding *b = env_lookup(e, name);
    if (b) {
        b->val = val;
        return;
    }
    env_define(e, name, val);
}

static void env_def_var(JsEnv *e, const char *name, JsVal val)
{
    JsEnv *f = e;
    while (f && !f->is_func && f->parent)
        f = f->parent;
    env_define(f ? f : e, name, val);
}

/* ------------------------------------------------------------------------- */
/*  AST                                                                      */
/* ------------------------------------------------------------------------- */
enum {
    N_NONE = 0, N_NUM, N_STR, N_IDENT, N_TRUE, N_FALSE, N_NULL, N_UNDEF,
    N_THIS, N_ARRAY, N_OBJECT, N_PROP, N_FUNC, N_CALL, N_MEMBER, N_INDEX,
    N_CHAIN, N_CHAIN_OP, N_NEW, N_ASSIGN, N_BIN, N_UN, N_COND, N_SEQ,
    N_UPDATE, N_TEMPLATE, N_REGEX, N_AWAIT, N_SPREAD,
    N_VAR, N_DECL, N_EXPR, N_BLOCK, N_IF, N_WHILE, N_DO, N_FOR, N_FOROF,
    N_FORIN, N_RETURN, N_BREAK, N_CONTINUE, N_EMPTY, N_THROW, N_TRY,
    N_CATCH,
    N_PAT_ARRAY, N_PAT_OBJECT, N_PROP_PAT, N_PAT_DEFAULT, N_PAT_REST
};

struct Node {
    u8 type;
    u8 op;
    u16 flags;
    Node *a, *b, *c, *d;
    Node *next;
    i64 num;
    const char *str;
};

static Node *nd(int type)
{
    Node *n = (Node *)js_alloc(sizeof(Node));
    if (!n) {
        static Node dummy;
        memset(&dummy, 0, sizeof(dummy));
        return &dummy;
    }
    memset(n, 0, sizeof(*n));
    n->type = (u8)type;
    return n;
}

static void nd_append(Node **head, Node **tail, Node *n)
{
    if (!n)
        return;
    if (*tail)
        (*tail)->next = n;
    else
        *head = n;
    *tail = n;
}

/* ------------------------------------------------------------------------- */
/*  Tokens                                                                   */
/* ------------------------------------------------------------------------- */
enum {
    OP_NONE = 0,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE, OP_SEQ, OP_SNE,
    OP_AND, OP_OR, OP_NULLISH, OP_NOT, OP_BAND, OP_BOR, OP_BXOR, OP_SHL,
    OP_SHR, OP_USHR,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW,
    OP_ASSIGN, OP_ADD_A, OP_SUB_A, OP_MUL_A, OP_DIV_A, OP_MOD_A,
    OP_POW_A, OP_SHL_A, OP_SHR_A, OP_USHR_A, OP_BAND_A, OP_BOR_A,
    OP_BXOR_A, OP_AND_A, OP_OR_A, OP_NULLISH_A,
    OP_INC, OP_DEC, OP_TYPEOF, OP_VOID, OP_DELETE, OP_IN, OP_INSTANCEOF,
    OP_ARROW, OP_OPTIONAL,
    OP_QUESTION, OP_COLON, OP_DOT, OP_COMMA, OP_SEMI, OP_ELLIPSIS,
    OP_LPAREN, OP_RPAREN, OP_LBRACE, OP_RBRACE, OP_LBRACKET, OP_RBRACKET
};

enum {
    TK_EOF = 0, TK_NUM, TK_STR, TK_ID, TK_PUNC, TK_REGEX, TK_TEMPLATE
};

typedef struct {
    int kind;
    int op;
    i64 num;
    const char *text;
    const char *text2;
    int line;
} Token;

static Token tok;
static const char *p_src;
static int p_len;
static int p_pos;
static int p_line = 1;
static int p_regex_ok = 1;
static int p_no_in;

static int tok_text_set(const char *s, int n)
{
    char *p = (char *)js_alloc((u32)n + 1);
    if (!p)
        return 0;
    for (int i = 0; i < n; i++)
        p[i] = s[i];
    p[n] = 0;
    tok.text = p;
    return 1;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode one backslash escape starting after the backslash.  Returns the
   new source position and writes UTF-8 bytes into out (if non-null). */
static int read_escape(const char *s, int pos, int len, char *out, int *on)
{
    if (pos >= len)
        return pos;
    char c = s[pos++];
    char tmp[8];
    int tn = 0;
    switch (c) {
    case 'n': tmp[tn++] = '\n'; break;
    case 't': tmp[tn++] = '\t'; break;
    case 'r': tmp[tn++] = '\r'; break;
    case 'b': tmp[tn++] = '\b'; break;
    case 'f': tmp[tn++] = '\f'; break;
    case 'v': tmp[tn++] = '\v'; break;
    case '0':
        if (pos < len && s[pos] >= '0' && s[pos] <= '9') {
            int v = 0;
            while (pos < len && s[pos] >= '0' && s[pos] <= '7' && v < 32)
                v = v * 8 + (s[pos++] - '0');
            tmp[tn++] = (char)v;
        } else {
            tmp[tn++] = 0;
        }
        break;
    case 'x': {
        int a = pos < len ? hexval(s[pos]) : -1;
        int b = pos + 1 < len ? hexval(s[pos + 1]) : -1;
        if (a >= 0 && b >= 0) {
            tmp[tn++] = (char)(a * 16 + b);
            pos += 2;
        } else {
            tmp[tn++] = 'x';
        }
        break;
    }
    case 'u': {
        unsigned cp = 0;
        int got = 0;
        if (pos < len && s[pos] == '{') {
            pos++;
            while (pos < len && s[pos] != '}') {
                int h = hexval(s[pos]);
                if (h < 0) break;
                cp = cp * 16 + (unsigned)h;
                pos++;
                got = 1;
            }
            if (pos < len && s[pos] == '}') pos++;
            if (!got) cp = 0;
        } else if (pos + 4 <= len) {
            int ok = 1;
            for (int i = 0; i < 4; i++) {
                int h = hexval(s[pos + i]);
                if (h < 0) { ok = 0; break; }
                cp = cp * 16 + (unsigned)h;
            }
            if (ok) { pos += 4; got = 1; }
        }
        if (!got) {
            tmp[tn++] = 'u';
        } else if (cp < 0x80) {
            tmp[tn++] = (char)cp;
        } else if (cp < 0x800) {
            tmp[tn++] = (char)(0xC0 | (cp >> 6));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            tmp[tn++] = (char)(0xE0 | (cp >> 12));
            tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
        } else {
            tmp[tn++] = (char)(0xF0 | (cp >> 18));
            tmp[tn++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            tmp[tn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            tmp[tn++] = (char)(0x80 | (cp & 0x3F));
        }
        break;
    }
    case '\n': break;              /* line continuation */
    case '\r':
        if (pos < len && s[pos] == '\n') pos++;
        break;
    default: tmp[tn++] = c; break;
    }
    if (out && on) {
        for (int i = 0; i < tn; i++)
            out[(*on)++] = tmp[i];
    }
    return pos;
}

static int punc_code(const char *s, int l)
{
    if (l == 3) {
        if (memcmp(s, "===", 3) == 0) return OP_SEQ;
        if (memcmp(s, "!==", 3) == 0) return OP_SNE;
        if (memcmp(s, ">>>", 3) == 0) return OP_USHR;
        if (memcmp(s, "...", 3) == 0) return OP_ELLIPSIS;
        if (memcmp(s, "**=", 3) == 0) return OP_POW_A;
        if (memcmp(s, "<<=", 3) == 0) return OP_SHL_A;
        if (memcmp(s, ">>=", 3) == 0) return OP_SHR_A;
        if (memcmp(s, "&&=", 3) == 0) return OP_AND_A;
        if (memcmp(s, "||=", 3) == 0) return OP_OR_A;
        if (memcmp(s, "??=", 3) == 0) return OP_NULLISH_A;
        return -1;
    }
    if (l == 4) {
        if (memcmp(s, ">>>=", 4) == 0) return OP_USHR_A;
        return -1;
    }
    if (l == 2) {
        if (s[0] == '=' && s[1] == '=') return OP_EQ;
        if (s[0] == '!' && s[1] == '=') return OP_NE;
        if (s[0] == '<' && s[1] == '=') return OP_LE;
        if (s[0] == '>' && s[1] == '=') return OP_GE;
        if (s[0] == '&' && s[1] == '&') return OP_AND;
        if (s[0] == '|' && s[1] == '|') return OP_OR;
        if (s[0] == '?' && s[1] == '?') return OP_NULLISH;
        if (s[0] == '*' && s[1] == '*') return OP_POW;
        if (s[0] == '+' && s[1] == '+') return OP_INC;
        if (s[0] == '-' && s[1] == '-') return OP_DEC;
        if (s[0] == '+' && s[1] == '=') return OP_ADD_A;
        if (s[0] == '-' && s[1] == '=') return OP_SUB_A;
        if (s[0] == '*' && s[1] == '=') return OP_MUL_A;
        if (s[0] == '/' && s[1] == '=') return OP_DIV_A;
        if (s[0] == '%' && s[1] == '=') return OP_MOD_A;
        if (s[0] == '<' && s[1] == '<') return OP_SHL;
        if (s[0] == '>' && s[1] == '>') return OP_SHR;
        if (s[0] == '&' && s[1] == '=') return OP_BAND_A;
        if (s[0] == '|' && s[1] == '=') return OP_BOR_A;
        if (s[0] == '^' && s[1] == '=') return OP_BXOR_A;
        if (s[0] == '=' && s[1] == '>') return OP_ARROW;
        if (s[0] == '?' && s[1] == '.') return OP_OPTIONAL;
        return -1;
    }
    switch (s[0]) {
    case '<': return OP_LT;
    case '>': return OP_GT;
    case '+': return OP_ADD;
    case '-': return OP_SUB;
    case '*': return OP_MUL;
    case '/': return OP_DIV;
    case '%': return OP_MOD;
    case '!': return OP_NOT;
    case '~': return OP_BXOR;
    case '&': return OP_BAND;
    case '|': return OP_BOR;
    case '^': return OP_BXOR;
    case '=': return OP_ASSIGN;
    case '?': return OP_QUESTION;
    case ':': return OP_COLON;
    case '.': return OP_DOT;
    case ',': return OP_COMMA;
    case ';': return OP_SEMI;
    case '(': return OP_LPAREN;
    case ')': return OP_RPAREN;
    case '{': return OP_LBRACE;
    case '}': return OP_RBRACE;
    case '[': return OP_LBRACKET;
    case ']': return OP_RBRACKET;
    default: return -2;
    }
}

static void tok_after(void)
{
    int r = 1;
    switch (tok.kind) {
    case TK_NUM: case TK_STR: case TK_REGEX: r = 0; break;
    case TK_TEMPLATE: r = (tok.op == 1 || tok.op == 2); break;
    case TK_ID: {
        static const char *const kws[] = {
            "return", "typeof", "instanceof", "in", "of", "new", "delete",
            "void", "throw", "case", "do", "else", "yield", "await", "if",
            "while", "for", "switch", "catch", "with", 0
        };
        r = 0;
        for (int i = 0; kws[i]; i++)
            if (strcmp(tok.text, kws[i]) == 0) { r = 1; break; }
        break;
    }
    case TK_PUNC:
        if (tok.op == OP_RPAREN || tok.op == OP_RBRACKET ||
            tok.op == OP_INC || tok.op == OP_DEC)
            r = 0;
        else
            r = 1;
        break;
    case TK_EOF: r = 1; break;
    default: break;
    }
    p_regex_ok = r;
}

/* Scan a template chunk.  resume=1 means the opening '}' of ${ } was just
   consumed.  tok.op: 0 = no-substitution, 1 = head, 2 = middle, 3 = tail. */
static int lex_template(int resume)
{
    int cap = 256;
    int n = 0;
    char *out = (char *)js_alloc((u32)cap);
    if (!out)
        return 0;
    int ended = 0;
    while (p_pos < p_len) {
        char c = p_src[p_pos++];
        if (c == '`') {
            ended = 1;
            break;
        }
        if (c == '$' && p_pos < p_len && p_src[p_pos] == '{') {
            p_pos++;
            ended = 2;
            break;
        }
        char buf[8];
        int bi = 0;
        if (c == '\\') {
            if (p_pos < p_len) {
                /* read_escape expects the position after the backslash */
                int start = p_pos;
                int np = read_escape(p_src, start, p_len, 0, 0);
                char tmp[8];
                int tn = 0;
                np = read_escape(p_src, start, p_len, tmp, &tn);
                for (int k = 0; k < tn; k++)
                    buf[bi++] = tmp[k];
                if (p_src[p_pos] == '\n' || p_src[p_pos] == '\r') {
                    /* line continuation may have been consumed by read_escape */
                    int k = 0;
                    (void)k;
                }
                p_pos = np;
            }
        } else {
            if (c == '\n')
                p_line++;
            buf[bi++] = c;
        }
        if (n + bi + 1 >= cap) {
            int ncap = cap * 2;
            char *no = (char *)js_alloc((u32)ncap);
            if (!no)
                return 0;
            for (int i = 0; i < n; i++)
                no[i] = out[i];
            out = no;
            cap = ncap;
        }
        for (int i = 0; i < bi; i++)
            out[n++] = buf[i];
    }
    out[n] = 0;
    tok.text = out;
    tok.kind = TK_TEMPLATE;
    tok.op = !resume ? (ended == 2 ? 1 : 0) : (ended == 2 ? 2 : 3);
    tok.line = p_line;
    tok_after();
    return 1;
}

static void tok_next(void)
{
    tok.kind = TK_EOF;
    tok.op = OP_NONE;
    tok.num = 0;
    tok.text = "";
    tok.text2 = "";
    tok.line = p_line;

    for (;;) {
        while (p_pos < p_len) {
            char c = p_src[p_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
                p_pos++;
                continue;
            }
            if (c == '\n') {
                p_pos++;
                p_line++;
                continue;
            }
            if (c == '#' && p_pos == 0 && p_len > 1 && p_src[1] == '!') {
                while (p_pos < p_len && p_src[p_pos] != '\n')
                    p_pos++;
                continue;
            }
            break;
        }
        if (p_pos >= p_len)
            break;
        char c = p_src[p_pos];
        if (c == '/' && p_pos + 1 < p_len && p_src[p_pos + 1] == '/') {
            p_pos += 2;
            while (p_pos < p_len && p_src[p_pos] != '\n')
                p_pos++;
            continue;
        }
        if (c == '/' && p_pos + 1 < p_len && p_src[p_pos + 1] == '*') {
            p_pos += 2;
            while (p_pos + 1 < p_len &&
                   !(p_src[p_pos] == '*' && p_src[p_pos + 1] == '/')) {
                if (p_src[p_pos] == '\n')
                    p_line++;
                p_pos++;
            }
            p_pos = p_pos + 2 <= p_len ? p_pos + 2 : p_len;
            continue;
        }
        break;
    }
    if (p_pos >= p_len) {
        tok.line = p_line;
        tok_after();
        return;
    }

    char c = p_src[p_pos];

    if (c == '`') {
        p_pos++;
        lex_template(0);
        return;
    }

    if ((c >= '0' && c <= '9') ||
        (c == '.' && p_pos + 1 < p_len && p_src[p_pos + 1] >= '0' &&
         p_src[p_pos + 1] <= '9')) {
        tok.kind = TK_NUM;
        i64 v = 0;
        if (c == '0' && p_pos + 1 < p_len &&
            (p_src[p_pos + 1] == 'x' || p_src[p_pos + 1] == 'X')) {
            p_pos += 2;
            int seen = 0;
            while (p_pos < p_len) {
                char h = p_src[p_pos];
                int d = hexval(h);
                if (d < 0) break;
                v = v * 16 + d;
                p_pos++;
                seen = 1;
            }
            if (!seen) v = 0;
        } else if (c == '0' && p_pos + 1 < p_len &&
                   (p_src[p_pos + 1] == 'b' || p_src[p_pos + 1] == 'B')) {
            p_pos += 2;
            while (p_pos < p_len && (p_src[p_pos] == '0' || p_src[p_pos] == '1'))
                v = v * 2 + (p_src[p_pos++] - '0');
        } else if (c == '0' && p_pos + 1 < p_len &&
                   (p_src[p_pos + 1] == 'o' || p_src[p_pos + 1] == 'O')) {
            p_pos += 2;
            while (p_pos < p_len && p_src[p_pos] >= '0' && p_src[p_pos] <= '7')
                v = v * 8 + (p_src[p_pos++] - '0');
        } else {
            while (p_pos < p_len && ((p_src[p_pos] >= '0' && p_src[p_pos] <= '9') ||
                                     p_src[p_pos] == '_')) {
                if (p_src[p_pos] != '_')
                    v = v * 10 + (p_src[p_pos] - '0');
                p_pos++;
            }
            /* Fractions are truncated: the kernel has no floating point. */
            if (p_pos < p_len && p_src[p_pos] == '.') {
                p_pos++;
                while (p_pos < p_len && ((p_src[p_pos] >= '0' && p_src[p_pos] <= '9') ||
                                         p_src[p_pos] == '_'))
                    p_pos++;
            }
            if (p_pos < p_len && (p_src[p_pos] == 'e' || p_src[p_pos] == 'E')) {
                p_pos++;
                if (p_pos < p_len && (p_src[p_pos] == '+' || p_src[p_pos] == '-'))
                    p_pos++;
                while (p_pos < p_len && p_src[p_pos] >= '0' && p_src[p_pos] <= '9')
                    p_pos++;
            }
        }
        if (p_pos < p_len && p_src[p_pos] == 'n')
            p_pos++;               /* BigInt suffix: keep the integer */
        tok.num = v;
        tok_after();
        return;
    }

    if (c == '"' || c == '\'') {
        char q = c;
        p_pos++;
        int cap = 128;
        int n = 0;
        char *out = (char *)js_alloc((u32)cap);
        if (!out) return;
        while (p_pos < p_len) {
            char ch = p_src[p_pos++];
            if (ch == q)
                break;
            char buf[8];
            int bi = 0;
            if (ch == '\\') {
                int nn = read_escape(p_src, p_pos, p_len, buf, &bi);
                p_pos = nn;
            } else {
                if (ch == '\n') p_line++;
                buf[bi++] = ch;
            }
            if (n + bi + 1 >= cap) {
                int ncap = cap * 2;
                char *no = (char *)js_alloc((u32)ncap);
                if (!no) return;
                for (int i = 0; i < n; i++)
                    no[i] = out[i];
                out = no;
                cap = ncap;
            }
            for (int i = 0; i < bi; i++)
                out[n++] = buf[i];
        }
        out[n] = 0;
        tok.text = out;
        tok.kind = TK_STR;
        tok_after();
        return;
    }

    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
        c == '$' || (unsigned char)c >= 0x80) {
        int start = p_pos;
        while (p_pos < p_len) {
            char h = p_src[p_pos];
            if (!((h >= 'a' && h <= 'z') || (h >= 'A' && h <= 'Z') ||
                  (h >= '0' && h <= '9') || h == '_' || h == '$' ||
                  (unsigned char)h >= 0x80))
                break;
            p_pos++;
        }
        tok_text_set(p_src + start, p_pos - start);
        tok.kind = TK_ID;
        tok_after();
        return;
    }

    if (c == '/' && p_regex_ok && !(p_pos + 1 < p_len &&
                                    (p_src[p_pos + 1] == '/' ||
                                     p_src[p_pos + 1] == '*'))) {
        /* Regular expression literal. */
        int start = ++p_pos;
        int in_class = 0;
        int ok = 0;
        while (p_pos < p_len) {
            char ch = p_src[p_pos];
            if (ch == '\\') {
                p_pos += 2;
                continue;
            }
            if (ch == '\n') break;
            if (ch == '[') in_class = 1;
            else if (ch == ']') in_class = 0;
            else if (ch == '/' && !in_class) {
                ok = 1;
                break;
            }
            p_pos++;
        }
        if (ok && p_pos <= p_len) {
            int patlen = p_pos - start;
            int fstart = ++p_pos;
            while (p_pos < p_len &&
                   ((p_src[p_pos] >= 'a' && p_src[p_pos] <= 'z') ||
                    (p_src[p_pos] >= 'A' && p_src[p_pos] <= 'Z')))
                p_pos++;
            tok_text_set(p_src + start, patlen);
            tok_text_set(p_src + fstart, p_pos - fstart);
            tok.text2 = tok.text;
            tok.text = js_dup_len(p_src + start, patlen);
            tok.kind = TK_REGEX;
            tok_after();
            return;
        }
        /* Not a valid regex after all: fall through and treat as '/'. */
        p_pos = start - 1;
    }

    if (c == '/' && p_regex_ok) {
        tok.kind = TK_PUNC;
        tok.op = OP_DIV;
        p_pos++;
        tok_after();
        return;
    }

    tok.kind = TK_PUNC;
    int rem = p_len - p_pos;
    int codes[4];
    int lens[4] = {4, 3, 2, 1};
    int found = 0;
    for (int li = 0; li < 4 && !found; li++) {
        int l = lens[li];
        if (l > rem) continue;
        int op = punc_code(p_src + p_pos, l);
        if (op != -1) {
            codes[0] = op;
            p_pos += l;
            tok.op = op;
            found = 1;
        }
    }
    if (!found) {
        p_pos++;
        tok.op = OP_NONE;
    }
    tok_after();
}

static int kw_is(const char *w)
{
    return tok.kind == TK_ID && strcmp(tok.text, w) == 0;
}

static int accept_op(int op)
{
    if (tok.kind == TK_PUNC && tok.op == op) {
        tok_next();
        return 1;
    }
    return 0;
}
/* ------------------------------------------------------------------------- */
/*  Parser                                                                   */
/* ------------------------------------------------------------------------- */
static Node *parse_assign(void);
static Node *parse_expr(void);
static Node *parse_statement(void);
static Node *parse_block_body(void);
static Node *parse_function_after_kw(int is_async, int is_decl);
static Node *try_parse_arrow(int is_async);
static Node *parse_binding_pattern(void);
static Node *parse_binding_element(void);
static Node *parse_postfix_ops(Node *base, int allow_call);
static Node *expr_to_pattern(Node *e);

static void perr(const char *msg)
{
    if (!js_failed)
        js_fail(msg);
}

static int expect_op(int op)
{
    if (accept_op(op))
        return 1;
    perr("syntax error: unexpected token");
    return 0;
}

typedef struct {
    Token tok;
    int pos;
    int line;
    int regex_ok;
    int no_in;
    int failed;
    char err[128];
} PState;

static void pstate_save(PState *s)
{
    s->tok = tok;
    s->pos = p_pos;
    s->line = p_line;
    s->regex_ok = p_regex_ok;
    s->no_in = p_no_in;
    s->failed = js_failed;
    int i = 0;
    while (js_error[i] && i < (int)sizeof(s->err) - 1) {
        s->err[i] = js_error[i];
        i++;
    }
    s->err[i] = 0;
}

static void pstate_restore(PState *s)
{
    tok = s->tok;
    p_pos = s->pos;
    p_line = s->line;
    p_regex_ok = s->regex_ok;
    p_no_in = s->no_in;
    js_failed = s->failed;
    int i = 0;
    while (s->err[i] && i < (int)sizeof(js_error) - 1) {
        js_error[i] = s->err[i];
        i++;
    }
    js_error[i] = 0;
}

static int is_ident_token(void)
{
    if (tok.kind != TK_ID)
        return 0;
    static const char *const bad[] = {
        "true", "false", "null", "undefined", "this", "if", "else", "for",
        "while", "do", "break", "continue", "return", "function", "var",
        "let", "const", "new", "typeof", "void", "delete", "in", "instanceof",
        "throw", "try", "catch", "finally", "switch", "case", "default",
        "class", "extends", "super", "import", "export", "with", "debugger",
        0
    };
    for (int i = 0; bad[i]; i++)
        if (strcmp(tok.text, bad[i]) == 0)
            return 0;
    return 1;
}

static Node *mk_ident(const char *s)
{
    Node *n = nd(N_IDENT);
    n->str = s;
    return n;
}

/* ---- binding patterns ---------------------------------------------------- */
static Node *parse_binding_pattern(void)
{
    if (tok.kind == TK_ID) {
        if (!is_ident_token() && !kw_is("async") && !kw_is("of"))
            perr("syntax error: bad binding name");
        Node *n = nd(N_IDENT);
        n->str = js_dup(tok.text);
        tok_next();
        return n;
    }
    if (accept_op(OP_LBRACKET)) {
        Node *arr = nd(N_PAT_ARRAY);
        Node *head = 0, *tail = 0;
        while (tok.kind != TK_EOF &&
               !(tok.kind == TK_PUNC && tok.op == OP_RBRACKET)) {
            if (accept_op(OP_COMMA)) {
                nd_append(&head, &tail, nd(N_UNDEF));
                continue;
            }
            Node *el;
            if (accept_op(OP_ELLIPSIS))
                el = nd(N_PAT_REST);
            else
                el = nd(N_PAT_REST);
            if (el->type == N_PAT_REST) {
                el->a = parse_binding_pattern();
                nd_append(&head, &tail, el);
                break;
            }
            el = parse_binding_element();
            nd_append(&head, &tail, el);
            if (!accept_op(OP_COMMA))
                break;
        }
        if (!expect_op(OP_RBRACKET))
            return arr;
        arr->a = head;
        return arr;
    }
    if (accept_op(OP_LBRACE)) {
        Node *obj = nd(N_PAT_OBJECT);
        Node *head = 0, *tail = 0;
        while (tok.kind != TK_EOF &&
               !(tok.kind == TK_PUNC && tok.op == OP_RBRACE)) {
            if (accept_op(OP_ELLIPSIS)) {
                Node *r = nd(N_PAT_REST);
                r->a = parse_binding_pattern();
                nd_append(&head, &tail, r);
                accept_op(OP_COMMA);
                break;
            }
            Node *pp = nd(N_PROP_PAT);
            char keybuf[128];
            keybuf[0] = 0;
            if (accept_op(OP_LBRACKET)) {
                pp->flags |= 1;
                pp->a = parse_assign();
                expect_op(OP_RBRACKET);
            } else if (tok.kind == TK_ID || tok.kind == TK_STR) {
                int k = 0;
                while (tok.text[k] && k < 127) {
                    keybuf[k] = tok.text[k];
                    k++;
                }
                keybuf[k] = 0;
                tok_next();
            } else if (tok.kind == TK_NUM) {
                char tmp[24];
                int k = 0;
                i64 v = tok.num;
                char rev[24];
                int rn = 0;
                if (!v) rev[rn++] = '0';
                while (v) { rev[rn++] = (char)('0' + (int)(v % 10)); v /= 10; }
                while (rn) tmp[k++] = rev[--rn];
                tmp[k] = 0;
                for (int i = 0; i <= k; i++) keybuf[i] = tmp[i];
                tok_next();
            } else {
                perr("syntax error: bad pattern key");
                break;
            }
            if (pp->flags & 1) {
                if (!expect_op(OP_COLON))
                    break;
                pp->b = parse_binding_element();
            } else if (accept_op(OP_COLON)) {
                pp->str = js_dup(keybuf);
                pp->b = parse_binding_element();
            } else {
                pp->str = js_dup(keybuf);
                Node *id = nd(N_IDENT);
                id->str = pp->str;
                if (accept_op(OP_ASSIGN)) {
                    Node *def = nd(N_PAT_DEFAULT);
                    def->a = id;
                    def->b = parse_assign();
                    pp->b = def;
                } else {
                    pp->b = id;
                }
            }
            nd_append(&head, &tail, pp);
            if (!accept_op(OP_COMMA))
                break;
        }
        if (!expect_op(OP_RBRACE))
            return obj;
        obj->a = head;
        return obj;
    }
    perr("syntax error: expected a binding");
    if (tok.kind != TK_EOF)
        tok_next();
    return nd(N_UNDEF);
}

static Node *parse_binding_element(void)
{
    Node *p = parse_binding_pattern();
    if (accept_op(OP_ASSIGN)) {
        Node *d = nd(N_PAT_DEFAULT);
        d->a = p;
        d->b = parse_assign();
        return d;
    }
    return p;
}

/* Parse a parameter list: caller is positioned at '('. */
static int parse_param_list(Node **out_head, Node **out_tail)
{
    if (!expect_op(OP_LPAREN))
        return 0;
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF &&
           !(tok.kind == TK_PUNC && tok.op == OP_RPAREN)) {
        Node *p;
        if (accept_op(OP_ELLIPSIS)) {
            p = nd(N_PAT_REST);
            p->a = parse_binding_pattern();
            nd_append(&head, &tail, p);
            accept_op(OP_COMMA);
            break;
        }
        p = parse_binding_element();
        nd_append(&head, &tail, p);
        if (js_failed)
            return 0;
        if (!accept_op(OP_COMMA))
            break;
    }
    if (!expect_op(OP_RPAREN))
        return 0;
    *out_head = head;
    *out_tail = tail;
    return 1;
}

/* ---- functions and arrows ------------------------------------------------ */
static Node *try_parse_arrow(int is_async)
{
    PState st;
    pstate_save(&st);
    Node *head = 0, *tail = 0;
    int ok = 0;
    if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
        ok = parse_param_list(&head, &tail);
    } else if (tok.kind == TK_ID) {
        Node *p = nd(N_IDENT);
        p->str = js_dup(tok.text);
        tok_next();
        nd_append(&head, &tail, p);
        ok = 1;
    }
    if (!ok || js_failed ||
        !(tok.kind == TK_PUNC && tok.op == OP_ARROW)) {
        pstate_restore(&st);
        return 0;
    }
    tok_next();
    Node *body;
    if (tok.kind == TK_PUNC && tok.op == OP_LBRACE)
        body = parse_block_body();
    else
        body = parse_assign();
    if (js_failed) {
        pstate_restore(&st);
        return 0;
    }
    Node *f = nd(N_FUNC);
    f->op = (u8)(JF_ARROW | (is_async ? JF_ASYNC : 0));
    f->a = head;
    f->b = body;
    return f;
}

static Node *parse_function_after_kw(int is_async, int is_decl)
{
    Node *f = nd(N_FUNC);
    f->op = (u8)(is_async ? JF_ASYNC : 0);
    if (tok.kind == TK_ID && !(tok.kind == TK_PUNC)) {
        /* A name is present unless the next token is '('. */
        if (!(tok.kind == TK_PUNC)) {
            char *nm = js_dup(tok.text);
            tok_next();
            if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
                f->str = nm;
            } else {
                f->str = nm;
            }
        }
    }
    if (f->str == 0 && is_decl)
        perr("syntax error: function needs a name");
    if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
        Node *h = 0, *t = 0;
        parse_param_list(&h, &t);
        f->a = h;
    } else {
        perr("syntax error: function needs parameters");
    }
    f->b = parse_block_body();
    return f;
}

/* ---- expressions --------------------------------------------------------- */
static Node *parse_args_list(void)
{
    Node *head = 0, *tail = 0;
    if (!expect_op(OP_LPAREN))
        return 0;
    while (tok.kind != TK_EOF &&
           !(tok.kind == TK_PUNC && tok.op == OP_RPAREN)) {
        Node *a;
        if (accept_op(OP_ELLIPSIS)) {
            a = nd(N_SPREAD);
            a->a = parse_assign();
        } else {
            a = parse_assign();
        }
        nd_append(&head, &tail, a);
        if (js_failed)
            break;
        if (!accept_op(OP_COMMA))
            break;
    }
    expect_op(OP_RPAREN);
    return head;
}

static Node *parse_template_literal(void)
{
    Node *t = nd(N_TEMPLATE);
    Node *head = 0, *tail = 0;
    int part = tok.op;
    if (part == 0 || part == 1 || part == 2 || part == 3) {
        Node *s = nd(N_STR);
        s->str = tok.text;
        nd_append(&head, &tail, s);
    }
    int first = part;
    if (first == 0) {
        tok_next();
        t->a = head;
        return t;
    }
    if (first != 1) {
        perr("syntax error: bad template");
        t->a = head;
        return t;
    }
    tok_next();                    /* first expression token */
    for (;;) {
        Node *e = parse_expr();
        nd_append(&head, &tail, e);
        if (js_failed)
            break;
        if (!(tok.kind == TK_PUNC && tok.op == OP_RBRACE)) {
            perr("syntax error: unterminated template");
            break;
        }
        lex_template(1);
        if (tok.kind != TK_TEMPLATE) {
            perr("syntax error: unterminated template");
            break;
        }
        int np = tok.op;
        Node *s = nd(N_STR);
        s->str = tok.text;
        nd_append(&head, &tail, s);
        if (np == 3) {
            tok_next();
            break;
        }
        if (np != 2) {
            perr("syntax error: bad template");
            break;
        }
        tok_next();
    }
    t->a = head;
    return t;
}

static int parse_params_current(Node **out_head, Node **out_tail)
{
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF &&
           !(tok.kind == TK_PUNC && tok.op == OP_RPAREN)) {
        Node *p;
        if (accept_op(OP_ELLIPSIS)) {
            p = nd(N_PAT_REST);
            p->a = parse_binding_pattern();
            nd_append(&head, &tail, p);
            accept_op(OP_COMMA);
            break;
        }
        p = parse_binding_element();
        nd_append(&head, &tail, p);
        if (js_failed) return 0;
        if (!accept_op(OP_COMMA)) break;
    }
    if (!expect_op(OP_RPAREN)) return 0;
    *out_head = head; *out_tail = tail;
    return 1;
}

static Node *parse_object_literal(void)
{
    Node *obj = nd(N_OBJECT);
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF &&
           !(tok.kind == TK_PUNC && tok.op == OP_RBRACE)) {
        if (accept_op(OP_ELLIPSIS)) {
            Node *sp = nd(N_SPREAD);
            sp->a = parse_assign();
            nd_append(&head, &tail, sp);
            if (!accept_op(OP_COMMA))
                break;
            continue;
        }
        Node *prop = nd(N_PROP);
        char keybuf[128];
        keybuf[0] = 0;
        int key_is_id = 0;
        if (accept_op(OP_LBRACKET)) {
            prop->flags |= 1;
            prop->a = parse_assign();
            expect_op(OP_RBRACKET);
        } else if (tok.kind == TK_ID || tok.kind == TK_STR) {
            key_is_id = tok.kind == TK_ID;
            int k = 0;
            while (tok.text[k] && k < 127) {
                keybuf[k] = tok.text[k];
                k++;
            }
            keybuf[k] = 0;
            tok_next();
        } else if (tok.kind == TK_NUM) {
            char tmp[24];
            int k = 0;
            i64 v = tok.num;
            char rev[24];
            int rn = 0;
            if (!v) rev[rn++] = '0';
            while (v) { rev[rn++] = (char)('0' + (int)(v % 10)); v /= 10; }
            while (rn) tmp[k++] = rev[--rn];
            tmp[k] = 0;
            for (int i = 0; i <= k; i++) keybuf[i] = tmp[i];
            tok_next();
        } else {
            perr("syntax error: bad property");
            break;
        }
        if (!(prop->flags & 1))
            prop->str = js_dup(keybuf);
        if (accept_op(OP_COLON)) {
            prop->b = parse_assign();
        } else if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
            Node *f = nd(N_FUNC);
            f->op = (u8)JF_METHOD;
            char *nm = js_dup(keybuf);
            tok_next();            /* first token inside '(' */
            Node *h = 0, *t = 0;
            parse_params_current(&h, &t);
            f->a = h;
            f->str = nm;
            f->b = parse_block_body();
            prop->b = f;
        } else if (key_is_id) {
            Node *id = nd(N_IDENT);
            id->str = prop->str;
            if (accept_op(OP_ASSIGN)) {
                Node *as = nd(N_ASSIGN);
                as->op = OP_ASSIGN;
                as->a = id;
                as->b = parse_assign();
                prop->b = as;
            } else {
                prop->b = id;
            }
        } else {
            perr("syntax error: bad shorthand property");
            break;
        }
        nd_append(&head, &tail, prop);
        if (js_failed)
            break;
        if (!accept_op(OP_COMMA))
            break;
    }
    expect_op(OP_RBRACE);
    obj->a = head;
    return obj;
}

static Node *parse_new(void);
static Node *parse_primary(void)
{
    if (tok.kind == TK_NUM) {
        Node *n = nd(N_NUM);
        n->num = tok.num;
        tok_next();
        return n;
    }
    if (tok.kind == TK_STR) {
        Node *n = nd(N_STR);
        n->str = tok.text;
        tok_next();
        return n;
    }
    if (tok.kind == TK_REGEX) {
        Node *n = nd(N_REGEX);
        n->str = tok.text;
        u8 fl = 0;
        const char *f = tok.text2;
        for (int i = 0; f && f[i]; i++) {
            if (f[i] == 'i') fl |= 1;
            else if (f[i] == 'g') fl |= 2;
            else if (f[i] == 'm') fl |= 4;
            else if (f[i] == 's') fl |= 8;
            else if (f[i] == 'y') fl |= 16;
        }
        n->num = fl;
        tok_next();
        return n;
    }
    if (tok.kind == TK_TEMPLATE) {
        return parse_template_literal();
    }
    if (tok.kind == TK_ID) {
        if (kw_is("true")) { tok_next(); return nd(N_TRUE); }
        if (kw_is("false")) { tok_next(); return nd(N_FALSE); }
        if (kw_is("null")) { tok_next(); return nd(N_NULL); }
        if (kw_is("undefined")) { tok_next(); return nd(N_UNDEF); }
        if (kw_is("this")) { tok_next(); return nd(N_THIS); }
        if (kw_is("function")) {
            tok_next();
            return parse_function_after_kw(0, 0);
        }
        if (kw_is("async")) {
            PState st;
            pstate_save(&st);
            tok_next();
            if (kw_is("function")) {
                tok_next();
                return parse_function_after_kw(1, 0);
            }
            pstate_restore(&st);
        }
        if (kw_is("new")) {
            tok_next();
            return parse_new();
        }
        Node *n = nd(N_IDENT);
        n->str = js_dup(tok.text);
        tok_next();
        return n;
    }
    if (accept_op(OP_LPAREN)) {
        Node *n = parse_expr();
        expect_op(OP_RPAREN);
        return n;
    }
    if (accept_op(OP_LBRACKET)) {
        Node *arr = nd(N_ARRAY);
        Node *head = 0, *tail = 0;
        while (tok.kind != TK_EOF &&
               !(tok.kind == TK_PUNC && tok.op == OP_RBRACKET)) {
            if (accept_op(OP_COMMA)) {
                nd_append(&head, &tail, nd(N_UNDEF));
                continue;
            }
            Node *item;
            if (accept_op(OP_ELLIPSIS)) {
                item = nd(N_SPREAD);
                item->a = parse_assign();
            } else {
                item = parse_assign();
            }
            nd_append(&head, &tail, item);
            if (js_failed)
                break;
            if (accept_op(OP_COMMA)) {
                if (tok.kind == TK_PUNC && tok.op == OP_RBRACKET)
                    break;
                continue;
            }
            break;
        }
        expect_op(OP_RBRACKET);
        arr->a = head;
        return arr;
    }
    if (accept_op(OP_LBRACE))
        return parse_object_literal();
    perr("syntax error: expected an expression");
    if (tok.kind != TK_EOF)
        tok_next();
    return nd(N_UNDEF);
}

static Node *parse_postfix_ops(Node *base, int allow_call)
{
    typedef struct {
        u8 kind;             /* 1 member, 2 index, 3 call */
        u8 optional;
        const char *name;
        Node *expr;
        Node *args;
    } LOp;
    LOp ops[48];
    int nops = 0;
    int any_opt = 0;
    for (;;) {
        if (nops >= 48)
            break;
        if (accept_op(OP_DOT)) {
            if (tok.kind != TK_ID) {
                perr("syntax error: expected property name");
                break;
            }
            ops[nops].kind = 1;
            ops[nops].optional = 0;
            ops[nops].name = js_dup(tok.text);
            ops[nops].expr = 0;
            ops[nops].args = 0;
            nops++;
            tok_next();
        } else if (tok.kind == TK_PUNC && tok.op == OP_OPTIONAL) {
            tok_next();
            any_opt = 1;
            if (tok.kind == TK_PUNC && tok.op == OP_LPAREN && allow_call) {
                ops[nops].kind = 3;
                ops[nops].optional = 1;
                ops[nops].args = parse_args_list();
                nops++;
            } else if (accept_op(OP_LBRACKET)) {
                ops[nops].kind = 2;
                ops[nops].optional = 1;
                ops[nops].expr = parse_expr();
                expect_op(OP_RBRACKET);
                nops++;
            } else if (tok.kind == TK_ID) {
                ops[nops].kind = 1;
                ops[nops].optional = 1;
                ops[nops].name = js_dup(tok.text);
                nops++;
                tok_next();
            } else {
                perr("syntax error: bad optional chain");
                break;
            }
        } else if (accept_op(OP_LBRACKET)) {
            ops[nops].kind = 2;
            ops[nops].optional = 0;
            ops[nops].expr = parse_expr();
            expect_op(OP_RBRACKET);
            nops++;
        } else if (tok.kind == TK_PUNC && tok.op == OP_LPAREN && allow_call) {
            ops[nops].kind = 3;
            ops[nops].optional = 0;
            ops[nops].args = parse_args_list();
            nops++;
        } else {
            break;
        }
        if (js_failed)
            break;
    }
    Node *cur = base;
    if (!any_opt) {
        for (int i = 0; i < nops; i++) {
            if (ops[i].kind == 1) {
                Node *m = nd(N_MEMBER);
                m->a = cur;
                m->str = ops[i].name;
                cur = m;
            } else if (ops[i].kind == 2) {
                Node *m = nd(N_INDEX);
                m->a = cur;
                m->b = ops[i].expr;
                cur = m;
            } else {
                Node *c = nd(N_CALL);
                c->a = cur;
                c->next = 0;
                c->b = ops[i].args;
                cur = c;
            }
        }
        return cur;
    }
    Node *ch = nd(N_CHAIN);
    ch->a = cur;
    Node *head = 0, *tail = 0;
    for (int i = 0; i < nops; i++) {
        Node *opn = nd(N_CHAIN_OP);
        opn->op = ops[i].kind;
        opn->flags = ops[i].optional ? 1 : 0;
        if (ops[i].kind == 1)
            opn->str = ops[i].name;
        else if (ops[i].kind == 2)
            opn->b = ops[i].expr;
        else
            opn->a = ops[i].args;     /* args list stored in a */
        nd_append(&head, &tail, opn);
    }
    ch->b = head;
    return ch;
}

static Node *parse_new(void)
{
    /* 'new' already consumed */
    Node *nw = nd(N_NEW);
    if (accept_op(OP_DOT)) {
        if (tok.kind == TK_ID)
            tok_next();
        return nd(N_UNDEF);
    }
    if (kw_is("new")) {
        tok_next();
        nw->a = parse_new();
    } else {
        nw->a = parse_postfix_ops(parse_primary(), 0);
    }
    if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
        /* parse_args_list expects to consume '(' itself */
        nw->b = parse_args_list();
    }
    return parse_postfix_ops(nw, 1);
}

static Node *parse_unary(void)
{
    if (tok.kind == TK_PUNC &&
        (tok.op == OP_NOT || tok.op == OP_SUB || tok.op == OP_ADD)) {
        int op = tok.op;
        tok_next();
        Node *u = nd(N_UN);
        u->op = (u8)op;
        u->a = parse_unary();
        return u;
    }
    if (tok.kind == TK_PUNC && (tok.op == OP_INC || tok.op == OP_DEC)) {
        int op = tok.op;
        tok_next();
        Node *u = nd(N_UPDATE);
        u->op = (u8)op;
        u->flags = 1;              /* prefix */
        u->a = parse_unary();
        return u;
    }
    if (kw_is("typeof")) {
        tok_next();
        Node *u = nd(N_UN);
        u->op = OP_TYPEOF;
        u->a = parse_unary();
        return u;
    }
    if (kw_is("void")) {
        tok_next();
        Node *u = nd(N_UN);
        u->op = OP_VOID;
        u->a = parse_unary();
        return u;
    }
    if (kw_is("delete")) {
        tok_next();
        Node *u = nd(N_UN);
        u->op = OP_DELETE;
        u->a = parse_unary();
        return u;
    }
    if (kw_is("await")) {
        tok_next();
        Node *u = nd(N_AWAIT);
        u->a = parse_unary();
        return u;
    }
    if (kw_is("new")) {
        tok_next();
        return parse_new();
    }
    Node *n = parse_postfix_ops(parse_primary(), 1);
    if (tok.kind == TK_PUNC && (tok.op == OP_INC || tok.op == OP_DEC)) {
        Node *u = nd(N_UPDATE);
        u->op = (u8)tok.op;
        u->flags = 0;              /* postfix */
        u->a = n;
        tok_next();
        return u;
    }
    return n;
}

static int bin_prec(int op)
{
    switch (op) {
    case OP_NULLISH: case OP_OR: return 1;
    case OP_AND: return 2;
    case OP_BOR: return 3;
    case OP_BXOR: return 4;
    case OP_BAND: return 5;
    case OP_EQ: case OP_NE: case OP_SEQ: case OP_SNE: return 6;
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: return 7;
    case OP_SHL: case OP_SHR: case OP_USHR: return 8;
    case OP_ADD: case OP_SUB: return 9;
    case OP_MUL: case OP_DIV: case OP_MOD: return 10;
    case OP_POW: return 11;
    default: return 0;
    }
}

static Node *parse_bin(int minprec)
{
    Node *left = parse_unary();
    if (js_failed)
        return left;
    for (;;) {
        if (js_failed)
            break;
        int op = OP_NONE;
        int pr = 0;
        if (tok.kind == TK_PUNC) {
            op = tok.op;
            pr = bin_prec(op);
        } else if (kw_is("instanceof")) {
            op = OP_INSTANCEOF;
            pr = 7;
        } else if (kw_is("in") && !p_no_in) {
            op = OP_IN;
            pr = 7;
        }
        if (pr < minprec || pr == 0)
            break;
        tok_next();
        Node *right = parse_bin(op == OP_POW ? pr : pr + 1);
        Node *b = nd(N_BIN);
        b->op = (u8)op;
        b->a = left;
        b->b = right;
        left = b;
    }
    return left;
}

static Node *parse_cond(void)
{
    Node *c = parse_bin(1);
    if (accept_op(OP_QUESTION)) {
        Node *n = nd(N_COND);
        n->a = c;
        n->b = parse_assign();
        expect_op(OP_COLON);
        n->c = parse_assign();
        return n;
    }
    return c;
}

static int is_assign_op(int op)
{
    switch (op) {
    case OP_ASSIGN: case OP_ADD_A: case OP_SUB_A: case OP_MUL_A:
    case OP_DIV_A: case OP_MOD_A: case OP_POW_A: case OP_SHL_A:
    case OP_SHR_A: case OP_USHR_A: case OP_BAND_A: case OP_BOR_A:
    case OP_BXOR_A: case OP_AND_A: case OP_OR_A: case OP_NULLISH_A:
        return 1;
    default:
        return 0;
    }
}

static Node *parse_assign(void)
{
    if (js_failed)
        return nd(N_UNDEF);
    if (tok.kind == TK_ID && kw_is("async")) {
        PState outer;
        pstate_save(&outer);
        tok_next();
        if (kw_is("function")) {
            tok_next();
            return parse_function_after_kw(1, 0);
        }
        if (tok.kind == TK_ID || (tok.kind == TK_PUNC && tok.op == OP_LPAREN)) {
            Node *arrow = try_parse_arrow(1);
            if (arrow)
                return arrow;
        }
        pstate_restore(&outer);
    } else if (tok.kind == TK_PUNC && tok.op == OP_LPAREN) {
        Node *arrow = try_parse_arrow(0);
        if (arrow)
            return arrow;
    } else if (tok.kind == TK_ID) {
        PState st;
        pstate_save(&st);
        tok_next();
        int is_arrow = tok.kind == TK_PUNC && tok.op == OP_ARROW;
        pstate_restore(&st);
        if (is_arrow) {
            Node *arrow = try_parse_arrow(0);
            if (arrow)
                return arrow;
        }
    }
    Node *left = parse_cond();
    if (tok.kind == TK_PUNC && is_assign_op(tok.op)) {
        int op = tok.op;
        if (op == OP_ASSIGN &&
            (left->type == N_ARRAY || left->type == N_OBJECT))
            left = expr_to_pattern(left);
        else if (left->type != N_IDENT && left->type != N_MEMBER &&
                 left->type != N_INDEX && left->type != N_PAT_ARRAY &&
                 left->type != N_PAT_OBJECT && left->type != N_UNDEF)
            perr("syntax error: invalid assignment target");
        tok_next();
        Node *n = nd(N_ASSIGN);
        n->op = (u8)op;
        n->a = left;
        n->b = parse_assign();
        return n;
    }
    return left;
}

static Node *expr_to_pattern(Node *e)
{
    if (!e)
        return e;
    if (e->type == N_ARRAY) {
        Node *p = nd(N_PAT_ARRAY);
        Node *head = 0, *tail = 0;
        for (Node *el = e->a; el; el = el->next) {
            Node *c;
            if (el->type == N_NONE || el->type == N_UNDEF) {
                c = nd(N_UNDEF);
            } else if (el->type == N_SPREAD) {
                c = nd(N_PAT_REST);
                c->a = expr_to_pattern(el->a);
            } else if (el->type == N_ASSIGN && el->op == OP_ASSIGN) {
                c = nd(N_PAT_DEFAULT);
                c->a = expr_to_pattern(el->a);
                c->b = el->b;
            } else {
                c = expr_to_pattern(el);
            }
            nd_append(&head, &tail, c);
        }
        p->a = head;
        return p;
    }
    if (e->type == N_OBJECT) {
        Node *p = nd(N_PAT_OBJECT);
        Node *head = 0, *tail = 0;
        for (Node *pr = e->a; pr; pr = pr->next) {
            if (pr->type == N_SPREAD) {
                Node *r = nd(N_PAT_REST);
                r->a = expr_to_pattern(pr->a);
                nd_append(&head, &tail, r);
                continue;
            }
            if (pr->type != N_PROP)
                continue;
            Node *pp = nd(N_PROP_PAT);
            pp->flags = pr->flags & 1;
            if (pp->flags & 1) {
                pp->a = pr->a;
                pp->b = expr_to_pattern(pr->b);
            } else {
                pp->str = pr->str;
                pp->b = expr_to_pattern(pr->b);
            }
            nd_append(&head, &tail, pp);
        }
        p->a = head;
        return p;
    }
    if (e->type == N_ASSIGN && e->op == OP_ASSIGN) {
        Node *d = nd(N_PAT_DEFAULT);
        d->a = expr_to_pattern(e->a);
        d->b = e->b;
        return d;
    }
    if (e->type == N_SPREAD) {
        Node *r = nd(N_PAT_REST);
        r->a = expr_to_pattern(e->a);
        return r;
    }
    return e;
}

static Node *parse_expr(void)
{
    Node *left = parse_assign();
    while (!js_failed && accept_op(OP_COMMA)) {
        Node *s = nd(N_SEQ);
        s->a = left;
        s->b = parse_assign();
        left = s;
    }
    return left;
}

/* ---- statements ---------------------------------------------------------- */
static void mark_block_flags(Node *b, Node *st)
{
    if (!st)
        return;
    if (st->type == N_VAR && st->op != 0)
        b->flags |= 1;
    if (st->type == N_FUNC && st->str)
        b->flags |= 1;
}

static Node *parse_block_body(void)
{
    Node *b = nd(N_BLOCK);
    if (!expect_op(OP_LBRACE))
        return b;
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF && !js_failed &&
           !(tok.kind == TK_PUNC && tok.op == OP_RBRACE)) {
        Node *st = parse_statement();
        if (st && st->type != N_NONE) {
            mark_block_flags(b, st);
            nd_append(&head, &tail, st);
        }
    }
    expect_op(OP_RBRACE);
    b->a = head;
    return b;
}

static Node *parse_var_decl(int kind, int consume_semi)
{
    Node *v = nd(N_VAR);
    v->op = (u8)kind;
    Node *head = 0, *tail = 0;
    for (;;) {
        Node *d = nd(N_DECL);
        d->a = parse_binding_pattern();
        if (js_failed)
            break;
        if (accept_op(OP_ASSIGN))
            d->b = parse_assign();
        nd_append(&head, &tail, d);
        if (!accept_op(OP_COMMA))
            break;
    }
    v->a = head;
    if (consume_semi)
        accept_op(OP_SEMI);
    return v;
}

static Node *parse_for(void)
{
    /* 'for' consumed */
    expect_op(OP_LPAREN);
    if (accept_op(OP_SEMI)) {
        Node *f = nd(N_FOR);
        if (!(tok.kind == TK_PUNC && tok.op == OP_SEMI))
            f->b = parse_expr();
        expect_op(OP_SEMI);
        if (!(tok.kind == TK_PUNC && tok.op == OP_RPAREN))
            f->c = parse_expr();
        expect_op(OP_RPAREN);
        f->d = parse_statement();
        return f;
    }
    Node *init = 0;
    int decl = 0;
    if (kw_is("var") || kw_is("let") || kw_is("const")) {
        int kind = kw_is("var") ? 0 : kw_is("let") ? 1 : 2;
        tok_next();
        int save_noin = p_no_in;
        p_no_in = 1;
        init = parse_var_decl(kind, 0);
        p_no_in = save_noin;
        decl = 1;
        if (kw_is("in") || kw_is("of")) {
            int is_of = kw_is("of");
            tok_next();
            int save_noin2 = p_no_in;
            p_no_in = 0;
            Node *rhs = parse_assign();
            p_no_in = save_noin2;
            expect_op(OP_RPAREN);
            Node *f = nd(is_of ? N_FOROF : N_FORIN);
            f->a = init;
            f->b = rhs;
            f->c = parse_statement();
            return f;
        }
    } else {
        int save_noin = p_no_in;
        p_no_in = 1;
        Node *e = parse_expr();
        p_no_in = save_noin;
        if (kw_is("in") || kw_is("of")) {
            int is_of = kw_is("of");
            tok_next();
            Node *rhs = parse_assign();
            expect_op(OP_RPAREN);
            Node *f = nd(is_of ? N_FOROF : N_FORIN);
            f->a = e;
            f->b = rhs;
            f->c = parse_statement();
            return f;
        }
        init = nd(N_EXPR);
        init->a = e;
    }
    (void)decl;
    expect_op(OP_SEMI);
    Node *f = nd(N_FOR);
    f->a = init;
    if (!(tok.kind == TK_PUNC && tok.op == OP_SEMI))
        f->b = parse_expr();
    expect_op(OP_SEMI);
    if (!(tok.kind == TK_PUNC && tok.op == OP_RPAREN))
        f->c = parse_expr();
    expect_op(OP_RPAREN);
    f->d = parse_statement();
    return f;
}

static Node *parse_statement(void)
{
    if (js_failed)
        return nd(N_NONE);
    if (tok.kind == TK_PUNC && tok.op == OP_LBRACE)
        return parse_block_body();
    if (accept_op(OP_SEMI))
        return nd(N_EMPTY);

    if (kw_is("var") || kw_is("let") || kw_is("const")) {
        int kind = kw_is("var") ? 0 : kw_is("let") ? 1 : 2;
        tok_next();
        return parse_var_decl(kind, 1);
    }
    if (kw_is("function")) {
        tok_next();
        return parse_function_after_kw(0, 1);
    }
    if (kw_is("async")) {
        PState st;
        pstate_save(&st);
        tok_next();
        if (kw_is("function")) {
            tok_next();
            return parse_function_after_kw(1, 1);
        }
        pstate_restore(&st);
    }
    if (kw_is("if")) {
        tok_next();
        expect_op(OP_LPAREN);
        Node *n = nd(N_IF);
        n->a = parse_expr();
        expect_op(OP_RPAREN);
        n->b = parse_statement();
        if (kw_is("else")) {
            tok_next();
            n->c = parse_statement();
        }
        return n;
    }
    if (kw_is("while")) {
        tok_next();
        expect_op(OP_LPAREN);
        Node *n = nd(N_WHILE);
        n->a = parse_expr();
        expect_op(OP_RPAREN);
        n->b = parse_statement();
        return n;
    }
    if (kw_is("do")) {
        tok_next();
        Node *n = nd(N_DO);
        n->b = parse_statement();
        if (!kw_is("while")) {
            perr("syntax error: do needs while");
            return n;
        }
        tok_next();
        expect_op(OP_LPAREN);
        n->a = parse_expr();
        expect_op(OP_RPAREN);
        accept_op(OP_SEMI);
        return n;
    }
    if (kw_is("for")) {
        tok_next();
        return parse_for();
    }
    if (kw_is("return")) {
        tok_next();
        Node *n = nd(N_RETURN);
        if (!(tok.kind == TK_PUNC &&
              (tok.op == OP_SEMI || tok.op == OP_RBRACE)) &&
            tok.kind != TK_EOF)
            n->a = parse_expr();
        accept_op(OP_SEMI);
        return n;
    }
    if (kw_is("break")) {
        tok_next();
        if (tok.kind == TK_ID)
            tok_next();
        accept_op(OP_SEMI);
        return nd(N_BREAK);
    }
    if (kw_is("continue")) {
        tok_next();
        if (tok.kind == TK_ID)
            tok_next();
        accept_op(OP_SEMI);
        return nd(N_CONTINUE);
    }
    if (kw_is("throw")) {
        tok_next();
        Node *n = nd(N_THROW);
        n->a = parse_expr();
        accept_op(OP_SEMI);
        return n;
    }
    if (kw_is("try")) {
        tok_next();
        Node *n = nd(N_TRY);
        n->a = parse_block_body();
        if (kw_is("catch")) {
            tok_next();
            Node *c = nd(N_CATCH);
            if (accept_op(OP_LPAREN)) {
                c->a = parse_binding_pattern();
                expect_op(OP_RPAREN);
            }
            c->b = parse_block_body();
            n->b = c;
        }
        if (kw_is("finally")) {
            tok_next();
            n->c = parse_block_body();
        }
        if (!n->b && !n->c)
            perr("syntax error: try needs catch or finally");
        return n;
    }
    if (kw_is("else") || kw_is("catch") || kw_is("finally")) {
        perr("syntax error: unexpected keyword");
        tok_next();
        return nd(N_NONE);
    }
    Node *n = nd(N_EXPR);
    n->a = parse_expr();
    accept_op(OP_SEMI);
    return n;
}
/* ========================================================================= */
/*  Stage 3: live DOM binding to the document tree in html.c                 */
/* ========================================================================= */
static int node_tag_is_frag(int node);
static JsVal n_elem_get_attr(JsVal, JsVal *, int);
static JsVal n_elem_set_attr(JsVal, JsVal *, int);
static JsVal n_elem_remove_attr(JsVal, JsVal *, int);
static JsVal n_elem_has_attr(JsVal, JsVal *, int);
static JsVal n_elem_toggle_attr(JsVal, JsVal *, int);
static JsVal n_elem_attr_names(JsVal, JsVal *, int);
static JsVal n_elem_append_child(JsVal, JsVal *, int);
static JsVal n_elem_insert_before(JsVal, JsVal *, int);
static JsVal n_elem_remove_child(JsVal, JsVal *, int);
static JsVal n_elem_replace_child(JsVal, JsVal *, int);
static JsVal n_elem_clone(JsVal, JsVal *, int);
static JsVal n_elem_contains(JsVal, JsVal *, int);
static JsVal n_elem_append_many(JsVal, JsVal *, int);
static JsVal n_elem_prepend_many(JsVal, JsVal *, int);
static JsVal n_elem_remove(JsVal, JsVal *, int);
static JsVal n_elem_replace_with(JsVal, JsVal *, int);
static JsVal n_elem_before(JsVal, JsVal *, int);
static JsVal n_elem_after(JsVal, JsVal *, int);
static JsVal n_elem_replace_children(JsVal, JsVal *, int);
static JsVal n_elem_query(JsVal, JsVal *, int);
static JsVal n_elem_query_all(JsVal, JsVal *, int);
static JsVal n_elem_get_by_class(JsVal, JsVal *, int);
static JsVal n_elem_get_by_tag(JsVal, JsVal *, int);
static JsVal n_elem_closest(JsVal, JsVal *, int);
static JsVal n_elem_matches(JsVal, JsVal *, int);
static JsVal n_elem_rect(JsVal, JsVal *, int);
static JsVal n_elem_add_event(JsVal, JsVal *, int);
static JsVal n_elem_remove_event(JsVal, JsVal *, int);
static JsVal n_elem_dispatch_event(JsVal, JsVal *, int);
static JsVal n_elem_click(JsVal, JsVal *, int);
static JsVal n_elem_focus(JsVal, JsVal *, int);
static JsVal n_elem_blur(JsVal, JsVal *, int);
static JsVal n_elem_noop(JsVal, JsVal *, int);
static int dom_this_node(JsVal thisv);
static JsVal n_crypto_randomuuid(JsVal, JsVal *, int);
static JsVal n_crypto_getrandomvalues(JsVal, JsVal *, int);
static JsVal n_blob_ctor(JsVal, JsVal *, int);
static JsVal n_formdata_ctor(JsVal, JsVal *, int);
static JsVal n_url_createobjecturl(JsVal, JsVal *, int);
static JsVal n_headers_ctor(JsVal, JsVal *, int);
static JsVal n_abortcontroller_ctor(JsVal, JsVal *, int);
static JsVal n_event_ctor(JsVal, JsVal *, int);
static JsVal n_customevent_ctor(JsVal, JsVal *, int);
static JsVal n_window_matchmedia(JsVal, JsVal *, int);
static JsVal n_elem_attach_shadow(JsVal, JsVal *, int);
static JsVal n_elem_submit(JsVal, JsVal *, int);
static JsVal n_elem_get_context(JsVal, JsVal *, int);
static JsVal n_elem_to_data_url(JsVal, JsVal *, int);
static JsVal n_elem_null_method(JsVal, JsVal *, int);
static JsVal n_doc_getbyid(JsVal, JsVal *, int);
static JsVal n_doc_create(JsVal, JsVal *, int);
static JsVal n_doc_create_ns(JsVal, JsVal *, int);
static JsVal n_doc_create_text(JsVal, JsVal *, int);
static JsVal n_doc_create_frag(JsVal, JsVal *, int);
static JsVal n_doc_create_comment(JsVal, JsVal *, int);
static JsVal n_doc_query(JsVal, JsVal *, int);
static JsVal n_doc_query_all(JsVal, JsVal *, int);
static JsVal n_doc_get_by_class(JsVal, JsVal *, int);
static JsVal n_doc_get_by_tag(JsVal, JsVal *, int);
static JsVal n_doc_get_by_name(JsVal, JsVal *, int);
static JsVal n_style_set_property(JsVal, JsVal *, int);
static JsVal n_style_get_property(JsVal, JsVal *, int);
static JsVal n_style_remove_property(JsVal, JsVal *, int);
static JsVal n_cls_add(JsVal, JsVal *, int);
static JsVal n_cls_remove(JsVal, JsVal *, int);
static JsVal n_cls_contains(JsVal, JsVal *, int);
static JsVal n_cls_toggle(JsVal, JsVal *, int);
static JsVal n_cls_replace(JsVal, JsVal *, int);
static JsVal n_cls_item(JsVal, JsVal *, int);
static JsVal n_true_method(JsVal, JsVal *, int);
static JsVal n_false_method(JsVal, JsVal *, int);
static JsVal n_perf_now(JsVal, JsVal *, int);
static JsVal n_event_prevent(JsVal, JsVal *, int);
static JsVal n_event_stop(JsVal, JsVal *, int);
static JsVal n_event_stop_imm(JsVal, JsVal *, int);
static JsVal n_event_path(JsVal, JsVal *, int);
static void dispatch_event(int node, const char *type, int bubbles);
static void dispatch_event_obj(int node, const char *type, JsVal ev, int bubbles);

#define JS_DOM_CACHE_MAX 16384

typedef struct JsListener {
    int node;
    char type[32];
    u8 capture;
    u8 once;
    JsVal fn;
    struct JsListener *next;
} JsListener;

static JsListener *listeners;
static JsEnv *globals;

static JsObj *dom_cache[JS_DOM_CACHE_MAX];
static JsObj *dom_doc_obj;
static JsObj *dom_win_obj;
static int dom_focus_node;

static char dom_tmp[8192];
static char dom_html_buf[32768];
static char dom_style_buf[4096];
static char dom_cls_buf[1024];
static int dom_qbuf[1024];

static int dom_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static char dom_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static char dom_upper(char c)
{
    return c >= 'a' && c <= 'z' ? (char)(c - 32) : c;
}

static int dom_streq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static int dom_ci_eq(const char *a, const char *b)
{
    while (*a && dom_lower(*a) == dom_lower(*b)) {
        a++;
        b++;
    }
    return dom_lower(*a) == dom_lower(*b);
}

static void dom_copy_n(char *dst, const char *src, int n)
{
    int i = 0;
    if (!dst || n <= 0)
        return;
    if (src)
        while (src[i] && i < n - 1) {
            dst[i] = src[i];
            i++;
        }
    dst[i] = 0;
}

static int dom_type_of(int node)
{
    int t = html_dom_type(node);
    if (t < 0)
        return -1;
    if (t == 0)
        return 9;
    if (t == 2)
        return 3;
    if (node_tag_is_frag(node))
        return 11;
    return 1;
}

static int node_tag_is_frag(int node)
{
    return html_dom_type(node) == 1 && dom_streq(html_dom_tag(node), "#fragment");
}

static void dom_attr_str(int node, const char *name, char *out, int max)
{
    if (!out || max <= 0)
        return;
    out[0] = 0;
    if (html_dom_type(node) == 1)
        html_dom_get_attr(node, name, out, max);
}

static JsVal make_array_val(void)
{
    JsObj *a = mk_obj(KJ_ARRAY);
    return v_obj(a);
}

static void array_put(JsVal a, JsVal v)
{
    if (a.t != JV_OBJ || !a.u.o || a.u.o->kind != KJ_ARRAY)
        return;
    int idx = a.u.o->arr_len;
    set_index(a, idx, v);
}

static JsVal dom_mk_node(int node)
{
    if (node < 0 || html_dom_type(node) < 0)
        return v_null();
    if (node == 0)
        return dom_doc_obj ? v_obj(dom_doc_obj) : v_null();
    if (node >= JS_DOM_CACHE_MAX)
        return v_null();
    JsObj *o = dom_cache[node];
    if (!o) {
        o = mk_obj(KJ_ELEMENT);
        if (!o)
            return v_null();
        o->index = node;
        dom_cache[node] = o;
    }
    return v_obj(o);
}

static JsVal dom_self_value(int node)
{
    if (node < 0)
        return dom_win_obj ? v_obj(dom_win_obj) : v_null();
    return dom_mk_node(node);
}

/* ---- inline style helpers ------------------------------------------------- */

static int dom_camel_to_kebab(const char *in, char *out, int max)
{
    int n = 0;
    if (!in || !in[0] || max < 2)
        return 0;
    if (in[0] == '-' && in[1] == '-') {
        while (in[n] && n < max - 1) {
            out[n] = in[n];
            n++;
        }
        out[n] = 0;
        return n;
    }
    if (strcmp(in, "cssFloat") == 0) {
        dom_copy_n(out, "float", max);
        return 5;
    }
    for (int i = 0; in[i] && n < max - 2; i++) {
        char c = in[i];
        if (c >= 'A' && c <= 'Z') {
            if (n > 0)
                out[n++] = '-';
            out[n++] = (char)(c + 32);
        } else if (c == '_') {
            out[n++] = '-';
        } else {
            out[n++] = c;
        }
    }
    out[n] = 0;
    return n;
}

static void dom_trim_range(const char *s, int *a, int *b)
{
    while (*a < *b && dom_ws(s[*a]))
        (*a)++;
    while (*b > *a && dom_ws(s[*b - 1]))
        (*b)--;
}

static int dom_style_get(int node, const char *prop, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (html_dom_type(node) != 1)
        return 0;
    char css[2048];
    if (!html_dom_get_attr(node, "style", css, sizeof(css)))
        return 0;
    int len = (int)strlen(css);
    int i = 0;
    while (i < len) {
        int s = i;
        while (i < len && css[i] != ';')
            i++;
        int e = i;
        if (i < len && css[i] == ';')
            i++;
        int c = s;
        while (c < e && css[c] != ':')
            c++;
        if (c >= e)
            continue;
        int na = s, nb = c;
        dom_trim_range(css, &na, &nb);
        int pn = nb - na;
        if (pn != (int)strlen(prop))
            continue;
        int eq = 1;
        for (int k = 0; k < pn; k++)
            if (dom_lower(css[na + k]) != dom_lower(prop[k])) {
                eq = 0;
                break;
            }
        if (!eq)
            continue;
        int va = c + 1, vb = e;
        dom_trim_range(css, &va, &vb);
        int vn = vb - va;
        if (vn > max - 1)
            vn = max - 1;
        for (int k = 0; k < vn; k++)
            out[k] = css[va + k];
        out[vn] = 0;
        return 1;
    }
    return 0;
}

static int dom_style_remove(int node, const char *prop);

static int dom_style_set(int node, const char *prop, const char *value)
{
    if (html_dom_type(node) != 1 || !prop || !prop[0])
        return 0;
    int vl = value ? (int)strlen(value) : 0;
    if (vl == 0)
        return dom_style_remove(node, prop);
    char old[2048];
    if (!html_dom_get_attr(node, "style", old, sizeof(old)))
        old[0] = 0;
    int on = (int)strlen(old);
    int outn = 0;
    int i = 0;
    int replaced = 0;
    dom_style_buf[0] = 0;
    while (i < on) {
        int s = i;
        while (i < on && old[i] != ';')
            i++;
        int e = i;
        if (i < on && old[i] == ';')
            i++;
        int c = s;
        while (c < e && old[c] != ':')
            c++;
        if (c < e) {
            int na = s, nb = c;
            dom_trim_range(old, &na, &nb);
            int pn = nb - na;
            int eq = pn == (int)strlen(prop);
            for (int k = 0; eq && k < pn; k++)
                if (dom_lower(old[na + k]) != dom_lower(prop[k]))
                    eq = 0;
            if (eq) {
                replaced = 1;
                continue;
            }
        } else {
            int na = s, nb = e;
            dom_trim_range(old, &na, &nb);
            if (na >= nb)
                continue;
        }
        if (outn > 0 && outn < (int)sizeof(dom_style_buf) - 1)
            dom_style_buf[outn++] = ';';
        for (int k = s; k < e && outn < (int)sizeof(dom_style_buf) - 1; k++)
            dom_style_buf[outn++] = old[k];
    }
    (void)replaced;
    if (outn > 0 && outn < (int)sizeof(dom_style_buf) - 1)
        dom_style_buf[outn++] = ';';
    int pl = (int)strlen(prop);
    for (int k = 0; k < pl && outn < (int)sizeof(dom_style_buf) - 2; k++)
        dom_style_buf[outn++] = prop[k];
    if (outn < (int)sizeof(dom_style_buf) - 2)
        dom_style_buf[outn++] = ':';
    for (int k = 0; k < vl && outn < (int)sizeof(dom_style_buf) - 2; k++)
        dom_style_buf[outn++] = value[k];
    dom_style_buf[outn] = 0;
    html_dom_set_attr(node, "style", dom_style_buf);
    return 1;
}

static int dom_style_remove(int node, const char *prop)
{
    if (html_dom_type(node) != 1 || !prop)
        return 0;
    char old[2048];
    if (!html_dom_get_attr(node, "style", old, sizeof(old)))
        return 0;
    int on = (int)strlen(old);
    int outn = 0, i = 0;
    dom_style_buf[0] = 0;
    while (i < on) {
        int s = i;
        while (i < on && old[i] != ';')
            i++;
        int e = i;
        if (i < on && old[i] == ';')
            i++;
        int c = s;
        while (c < e && old[c] != ':')
            c++;
        if (c < e) {
            int na = s, nb = c;
            dom_trim_range(old, &na, &nb);
            int pn = nb - na;
            int eq = pn == (int)strlen(prop);
            for (int k = 0; eq && k < pn; k++)
                if (dom_lower(old[na + k]) != dom_lower(prop[k]))
                    eq = 0;
            if (eq)
                continue;
        } else {
            int na = s, nb = e;
            dom_trim_range(old, &na, &nb);
            if (na >= nb)
                continue;
        }
        if (outn > 0 && outn < (int)sizeof(dom_style_buf) - 1)
            dom_style_buf[outn++] = ';';
        for (int k = s; k < e && outn < (int)sizeof(dom_style_buf) - 1; k++)
            dom_style_buf[outn++] = old[k];
    }
    dom_style_buf[outn] = 0;
    html_dom_set_attr(node, "style", dom_style_buf);
    return 1;
}

/* ---- classList helpers ---------------------------------------------------- */

static int dom_cls_has(const char *list, const char *cls)
{
    if (!list || !cls || !cls[0])
        return 0;
    int cl = (int)strlen(cls);
    int i = 0;
    while (list[i]) {
        while (list[i] && dom_ws(list[i]))
            i++;
        int s = i;
        while (list[i] && !dom_ws(list[i]))
            i++;
        int n = i - s;
        if (n == cl) {
            int eq = 1;
            for (int k = 0; k < n; k++)
                if (list[s + k] != cls[k]) {
                    eq = 0;
                    break;
                }
            if (eq)
                return 1;
        }
    }
    return 0;
}

static int dom_cls_add(int node, const char *cls)
{
    if (!cls || !cls[0])
        return 0;
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    if (dom_cls_has(dom_cls_buf, cls))
        return 0;
    int n = (int)strlen(dom_cls_buf);
    if (n > 0 && n < (int)sizeof(dom_cls_buf) - 2)
        dom_cls_buf[n++] = ' ';
    int cl = (int)strlen(cls);
    for (int i = 0; i < cl && n < (int)sizeof(dom_cls_buf) - 1; i++)
        dom_cls_buf[n++] = cls[i];
    dom_cls_buf[n] = 0;
    html_dom_set_attr(node, "class", dom_cls_buf);
    return 1;
}

static int dom_cls_remove(int node, const char *cls)
{
    if (!cls || !cls[0])
        return 0;
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    if (!dom_cls_has(dom_cls_buf, cls))
        return 0;
    char src[1024];
    dom_copy_n(src, dom_cls_buf, sizeof(src));
    int outn = 0;
    int i = 0;
    while (src[i]) {
        while (src[i] && dom_ws(src[i]))
            i++;
        int s = i;
        while (src[i] && !dom_ws(src[i]))
            i++;
        int n = i - s;
        if (n <= 0)
            break;
        if (n == (int)strlen(cls)) {
            int eq = 1;
            for (int k = 0; k < n; k++)
                if (src[s + k] != cls[k]) {
                    eq = 0;
                    break;
                }
            if (eq)
                continue;
        }
        if (outn > 0)
            dom_cls_buf[outn++] = ' ';
        for (int k = 0; k < n; k++)
            dom_cls_buf[outn++] = src[s + k];
    }
    dom_cls_buf[outn] = 0;
    html_dom_set_attr(node, "class", dom_cls_buf);
    return 1;
}

static JsVal n_cls_add(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_undef();
    int node = thisv.u.o->index;
    for (int i = 0; i < argc; i++) {
        JsVal s = to_strv(args[i]);
        if (s.t == JV_STR && s.u.s)
            dom_cls_add(node, s.u.s->s);
    }
    return v_undef();
}

static JsVal n_cls_remove(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_undef();
    int node = thisv.u.o->index;
    for (int i = 0; i < argc; i++) {
        JsVal s = to_strv(args[i]);
        if (s.t == JV_STR && s.u.s)
            dom_cls_remove(node, s.u.s->s);
    }
    return v_undef();
}

static JsVal n_cls_contains(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_bool(0);
    int node = thisv.u.o->index;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s)
        return v_bool(0);
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    return v_bool(dom_cls_has(dom_cls_buf, s.u.s->s));
}

static JsVal n_cls_toggle(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_bool(0);
    int node = thisv.u.o->index;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s)
        return v_bool(0);
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    int has = dom_cls_has(dom_cls_buf, s.u.s->s);
    if (argc > 1) {
        int want = truthy(args[1]);
        if (want && !has) dom_cls_add(node, s.u.s->s);
        else if (!want && has) dom_cls_remove(node, s.u.s->s);
        return v_bool(want);
    }
    if (has) {
        dom_cls_remove(node, s.u.s->s);
        return v_bool(0);
    }
    dom_cls_add(node, s.u.s->s);
    return v_bool(1);
}

static JsVal n_cls_replace(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_bool(0);
    int node = thisv.u.o->index;
    JsVal a = to_strv(arg(args, argc, 0));
    JsVal b = to_strv(arg(args, argc, 1));
    if (a.t != JV_STR || !a.u.s || b.t != JV_STR || !b.u.s)
        return v_bool(0);
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    if (!dom_cls_has(dom_cls_buf, a.u.s->s))
        return v_bool(0);
    dom_cls_remove(node, a.u.s->s);
    dom_cls_add(node, b.u.s->s);
    return v_bool(1);
}

static JsVal n_cls_item(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_null();
    int node = thisv.u.o->index;
    int want = (int)to_num(arg(args, argc, 0));
    dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
    int i = 0, idx = 0;
    while (dom_cls_buf[i]) {
        while (dom_cls_buf[i] && dom_ws(dom_cls_buf[i]))
            i++;
        int s = i;
        while (dom_cls_buf[i] && !dom_ws(dom_cls_buf[i]))
            i++;
        int n = i - s;
        if (n <= 0)
            break;
        if (idx == want)
            return v_str_len(dom_cls_buf + s, n);
        idx++;
    }
    return v_null();
}

/* ---- element property access ---------------------------------------------- */

static const char *const dom_attr_props[] = {
    "href", "src", "alt", "title", "name", "type", "placeholder",
    "min", "max", "step", "pattern", "action", "method", "target",
    "rel", "download", "accept", "autocomplete", "dir", "lang", "role",
    "slot", "label", "list", "form", "for", "htmlFor", "colSpan",
    "rowSpan", "tabIndex", "spellcheck", "inputMode", "enterKeyHint",
    "xmlns", "viewBox", "d", "fill", "stroke", "strokeWidth",
    0
};

static const char *const dom_bool_props[] = {
    "checked", "disabled", "selected", "multiple", "required", "readOnly",
    "autofocus", "hidden", "open", "controls", "loop", "muted", "autoplay",
    "playsInline", "defaultChecked", "defaultSelected", "noValidate",
    "draggable", "contentEditable",
    0
};

static const char *dom_attr_for_prop(const char *name)
{
    if (strcmp(name, "htmlFor") == 0) return "for";
    if (strcmp(name, "readOnly") == 0) return "readonly";
    if (strcmp(name, "tabIndex") == 0) return "tabindex";
    if (strcmp(name, "colSpan") == 0) return "colspan";
    if (strcmp(name, "rowSpan") == 0) return "rowspan";
    if (strcmp(name, "inputMode") == 0) return "inputmode";
    if (strcmp(name, "enterKeyHint") == 0) return "enterkeyhint";
    if (strcmp(name, "playsInline") == 0) return "playsinline";
    if (strcmp(name, "noValidate") == 0) return "novalidate";
    if (strcmp(name, "contentEditable") == 0) return "contenteditable";
    return name;
}

static int dom_prop_is_bool(const char *name)
{
    for (int i = 0; dom_bool_props[i]; i++)
        if (strcmp(dom_bool_props[i], name) == 0)
            return 1;
    return 0;
}

static JsVal dom_make_array_children(int node, int elements_only)
{
    JsVal arr = make_array_val();
    if (arr.t != JV_OBJ || !arr.u.o)
        return arr;
    for (int c = html_dom_first_child(node); c >= 0; c = html_dom_next(c)) {
        if (elements_only && html_dom_type(c) != 1)
            continue;
        array_put(arr, dom_mk_node(c));
        if (arr.u.o->arr_len >= 4096)
            break;
    }
    return arr;
}

static int dom_next_elem_node(int node)
{
    for (int c = html_dom_next(node); c >= 0; c = html_dom_next(c))
        if (html_dom_type(c) == 1)
            return c;
    return -1;
}

static int dom_prev_elem_node(int node)
{
    for (int c = html_dom_prev(node); c >= 0; c = html_dom_prev(c))
        if (html_dom_type(c) == 1)
            return c;
    return -1;
}

static int dom_first_elem_node(int node)
{
    for (int c = html_dom_first_child(node); c >= 0; c = html_dom_next(c))
        if (html_dom_type(c) == 1)
            return c;
    return -1;
}

static int dom_last_elem_node(int node)
{
    for (int c = html_dom_last_child(node); c >= 0; c = html_dom_prev(c))
        if (html_dom_type(c) == 1)
            return c;
    return -1;
}

static int dom_count_children(int node, int elements_only)
{
    int n = 0;
    for (int c = html_dom_first_child(node); c >= 0; c = html_dom_next(c))
        if (!elements_only || html_dom_type(c) == 1)
            n++;
    return n;
}

/* All mutation/query natives for nodes come before this point's callers. */
static JsVal dom_elem_get(JsObj *o, const char *name, int *handled)
{
    *handled = 1;
    int node = o->index;
    int ntype = html_dom_type(node);
    if (ntype < 0)
        return v_null();
    int domkind = dom_type_of(node);

    if (strcmp(name, "nodeType") == 0)
        return v_num(domkind);
    if (strcmp(name, "tagName") == 0 || strcmp(name, "nodeName") == 0) {
        if (ntype == 2)
            return v_str("#text");
        if (ntype == 0)
            return v_str("#document");
        if (domkind == 11)
            return v_str("#document-fragment");
        dom_copy_n(dom_tmp, html_dom_tag(node), sizeof(dom_tmp));
        for (int i = 0; dom_tmp[i]; i++)
            dom_tmp[i] = dom_upper(dom_tmp[i]);
        return v_str(dom_tmp);
    }
    if (strcmp(name, "localName") == 0) {
        if (ntype == 1)
            return v_str(html_dom_tag(node));
        return v_null();
    }
    if (strcmp(name, "ownerDocument") == 0)
        return dom_doc_obj ? v_obj(dom_doc_obj) : v_null();
    if (strcmp(name, "id") == 0) {
        dom_attr_str(node, "id", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "className") == 0) {
        dom_attr_str(node, "class", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "classList") == 0) {
        JsObj *cl = mk_obj(KJ_CLASSLIST);
        if (!cl)
            return v_undef();
        cl->index = node;
        return v_obj(cl);
    }
    if (strcmp(name, "style") == 0) {
        JsObj *st = mk_obj(KJ_STYLE);
        if (!st)
            return v_undef();
        st->index = node;
        return v_obj(st);
    }
    if (strcmp(name, "dataset") == 0) {
        JsObj *ds = mk_obj(KJ_DATASET);
        if (!ds)
            return v_undef();
        ds->index = node;
        return v_obj(ds);
    }
    if (strcmp(name, "children") == 0)
        return dom_make_array_children(node, 1);
    if (strcmp(name, "childNodes") == 0)
        return dom_make_array_children(node, 0);
    if (strcmp(name, "childElementCount") == 0 ||
        strcmp(name, "childrenLength") == 0)
        return v_num(dom_count_children(node, 1));
    if (strcmp(name, "firstChild") == 0)
        return dom_mk_node(html_dom_first_child(node));
    if (strcmp(name, "lastChild") == 0)
        return dom_mk_node(html_dom_last_child(node));
    if (strcmp(name, "firstElementChild") == 0)
        return dom_mk_node(dom_first_elem_node(node));
    if (strcmp(name, "lastElementChild") == 0)
        return dom_mk_node(dom_last_elem_node(node));
    if (strcmp(name, "nextSibling") == 0)
        return dom_mk_node(html_dom_next(node));
    if (strcmp(name, "previousSibling") == 0)
        return dom_mk_node(html_dom_prev(node));
    if (strcmp(name, "nextElementSibling") == 0)
        return dom_mk_node(dom_next_elem_node(node));
    if (strcmp(name, "previousElementSibling") == 0)
        return dom_mk_node(dom_prev_elem_node(node));
    if (strcmp(name, "parentNode") == 0)
        return dom_mk_node(html_dom_parent(node));
    if (strcmp(name, "parentElement") == 0) {
        int p = html_dom_parent(node);
        return dom_mk_node(p > 0 ? p : -1);
    }
    if (strcmp(name, "textContent") == 0 || strcmp(name, "innerText") == 0) {
        if (ntype == 2) {
            html_dom_text(node, dom_tmp, sizeof(dom_tmp));
            return v_str(dom_tmp);
        }
        html_dom_all_text(node, dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "nodeValue") == 0 || strcmp(name, "data") == 0) {
        if (ntype == 2) {
            html_dom_text(node, dom_tmp, sizeof(dom_tmp));
            return v_str(dom_tmp);
        }
        return v_null();
    }
    if (strcmp(name, "innerHTML") == 0) {
        if (ntype == 1) {
            html_dom_get_inner_html(node, dom_html_buf, sizeof(dom_html_buf));
            return v_str(dom_html_buf);
        }
        return v_str("");
    }
    if (strcmp(name, "outerHTML") == 0) {
        html_dom_get_html(node, dom_html_buf, sizeof(dom_html_buf));
        return v_str(dom_html_buf);
    }
    if (strcmp(name, "value") == 0) {
        html_dom_get_value(node, dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "defaultValue") == 0) {
        dom_attr_str(node, "value", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "width") == 0 || strcmp(name, "height") == 0) {
        int is_w = name[0] == 'w';
        dom_attr_str(node, is_w ? "width" : "height", dom_tmp, sizeof(dom_tmp));
        if (dom_tmp[0]) {
            i64 v = 0;
            int neg = 0, i = 0;
            if (dom_tmp[0] == '-') { neg = 1; i = 1; }
            while (dom_tmp[i] >= '0' && dom_tmp[i] <= '9')
                v = v * 10 + (dom_tmp[i++] - '0');
            return v_num(neg ? -v : v);
        }
        if (dom_streq(html_dom_tag(node), "canvas"))
            return v_num(is_w ? 300 : 150);
        return v_num(0);
    }
    if (strcmp(name, "offsetWidth") == 0 || strcmp(name, "clientWidth") == 0 ||
        strcmp(name, "scrollWidth") == 0) {
        int x, y, w, h;
        if (!html_dom_box(node, &x, &y, &w, &h)) return v_num(0);
        return v_num(w);
    }
    if (strcmp(name, "offsetHeight") == 0 || strcmp(name, "clientHeight") == 0 ||
        strcmp(name, "scrollHeight") == 0) {
        int x, y, w, h;
        if (!html_dom_box(node, &x, &y, &w, &h)) return v_num(0);
        return v_num(h);
    }
    if (strcmp(name, "offsetTop") == 0 || strcmp(name, "clientTop") == 0) {
        int x, y, w, h;
        if (!html_dom_box(node, &x, &y, &w, &h)) return v_num(0);
        return v_num(y);
    }
    if (strcmp(name, "offsetLeft") == 0 || strcmp(name, "clientLeft") == 0) {
        int x, y, w, h;
        if (!html_dom_box(node, &x, &y, &w, &h)) return v_num(0);
        return v_num(x);
    }
    if (strcmp(name, "scrollTop") == 0 || strcmp(name, "scrollLeft") == 0) {
        JsProp *p = find_prop(o, name);
        return p ? p->val : v_num(0);
    }
    if (strcmp(name, "files") == 0)
        return make_array_val();
    if (strcmp(name, "selectedIndex") == 0)
        return v_num(-1);
    if (strcmp(name, "form") == 0) {
        for (int p = html_dom_parent(node); p > 0; p = html_dom_parent(p))
            if (dom_streq(html_dom_tag(p), "form"))
                return dom_mk_node(p);
        return v_null();
    }
    /* reflected boolean attributes */
    if (dom_prop_is_bool(name)) {
        const char *an = dom_attr_for_prop(name);
        if (strcmp(name, "defaultChecked") == 0) an = "checked";
        if (strcmp(name, "defaultSelected") == 0) an = "selected";
        return v_bool(html_dom_has_attr(node, an));
    }
    /* reflected string attributes */
    for (int i = 0; dom_attr_props[i]; i++) {
        if (strcmp(dom_attr_props[i], name) == 0) {
            const char *an = dom_attr_for_prop(name);
            if (strcmp(name, "for") == 0) an = "for";
            if (strcmp(name, "form") == 0) an = "form";
            dom_attr_str(node, an, dom_tmp, sizeof(dom_tmp));
            return v_str(dom_tmp);
        }
    }

    if (strcmp(name, "getAttribute") == 0)
        return mk_native("getAttribute", n_elem_get_attr);
    if (strcmp(name, "setAttribute") == 0)
        return mk_native("setAttribute", n_elem_set_attr);
    if (strcmp(name, "removeAttribute") == 0)
        return mk_native("removeAttribute", n_elem_remove_attr);
    if (strcmp(name, "hasAttribute") == 0)
        return mk_native("hasAttribute", n_elem_has_attr);
    if (strcmp(name, "toggleAttribute") == 0)
        return mk_native("toggleAttribute", n_elem_toggle_attr);
    if (strcmp(name, "getAttributeNames") == 0)
        return mk_native("getAttributeNames", n_elem_attr_names);
    if (strcmp(name, "attachShadow") == 0)
        return mk_native("attachShadow", n_elem_attach_shadow);
    if (strcmp(name, "requestFullscreen") == 0 ||
        strcmp(name, "webkitRequestFullscreen") == 0 ||
        strcmp(name, "mozRequestFullScreen") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "play") == 0 || strcmp(name, "pause") == 0 ||
        strcmp(name, "load") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "canPlayType") == 0)
        return mk_native("canPlayType", n_elem_null_method);
    if (strcmp(name, "appendChild") == 0)
        return mk_native("appendChild", n_elem_append_child);
    if (strcmp(name, "insertBefore") == 0)
        return mk_native("insertBefore", n_elem_insert_before);
    if (strcmp(name, "removeChild") == 0)
        return mk_native("removeChild", n_elem_remove_child);
    if (strcmp(name, "replaceChild") == 0)
        return mk_native("replaceChild", n_elem_replace_child);
    if (strcmp(name, "cloneNode") == 0)
        return mk_native("cloneNode", n_elem_clone);
    if (strcmp(name, "contains") == 0)
        return mk_native("contains", n_elem_contains);
    if (strcmp(name, "append") == 0)
        return mk_native("append", n_elem_append_many);
    if (strcmp(name, "prepend") == 0)
        return mk_native("prepend", n_elem_prepend_many);
    if (strcmp(name, "remove") == 0)
        return mk_native("remove", n_elem_remove);
    if (strcmp(name, "replaceWith") == 0)
        return mk_native("replaceWith", n_elem_replace_with);
    if (strcmp(name, "before") == 0)
        return mk_native("before", n_elem_before);
    if (strcmp(name, "after") == 0)
        return mk_native("after", n_elem_after);
    if (strcmp(name, "replaceChildren") == 0)
        return mk_native("replaceChildren", n_elem_replace_children);
    if (strcmp(name, "querySelector") == 0)
        return mk_native("querySelector", n_elem_query);
    if (strcmp(name, "querySelectorAll") == 0)
        return mk_native("querySelectorAll", n_elem_query_all);
    if (strcmp(name, "getElementsByClassName") == 0)
        return mk_native("getElementsByClassName", n_elem_get_by_class);
    if (strcmp(name, "getElementsByTagName") == 0)
        return mk_native("getElementsByTagName", n_elem_get_by_tag);
    if (strcmp(name, "closest") == 0)
        return mk_native("closest", n_elem_closest);
    if (strcmp(name, "matches") == 0)
        return mk_native("matches", n_elem_matches);
    if (strcmp(name, "getBoundingClientRect") == 0)
        return mk_native("getBoundingClientRect", n_elem_rect);
    if (strcmp(name, "addEventListener") == 0)
        return mk_native("addEventListener", n_elem_add_event);
    if (strcmp(name, "removeEventListener") == 0)
        return mk_native("removeEventListener", n_elem_remove_event);
    if (strcmp(name, "dispatchEvent") == 0)
        return mk_native("dispatchEvent", n_elem_dispatch_event);
    if (strcmp(name, "click") == 0)
        return mk_native("click", n_elem_click);
    if (strcmp(name, "focus") == 0)
        return mk_native("focus", n_elem_focus);
    if (strcmp(name, "blur") == 0)
        return mk_native("blur", n_elem_blur);
    if (strcmp(name, "select") == 0)
        return mk_native("select", n_elem_noop);
    if (strcmp(name, "submit") == 0)
        return mk_native("submit", n_elem_submit);
    if (strcmp(name, "reset") == 0)
        return mk_native("reset", n_elem_noop);
    if (strcmp(name, "scrollIntoView") == 0)
        return mk_native("scrollIntoView", n_elem_noop);
    if (strcmp(name, "scrollTo") == 0)
        return mk_native("scrollTo", n_elem_noop);
    if (strcmp(name, "setSelectionRange") == 0)
        return mk_native("setSelectionRange", n_elem_noop);
    if (strcmp(name, "setPointerCapture") == 0 ||
        strcmp(name, "releasePointerCapture") == 0 ||
        strcmp(name, "animate") == 0 ||
        strcmp(name, "showModal") == 0 || strcmp(name, "close") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "getContext") == 0)
        return mk_native("getContext", n_elem_get_context);
    if (strcmp(name, "toDataURL") == 0)
        return mk_native("toDataURL", n_elem_to_data_url);
    if (strcmp(name, "captureStream") == 0)
        return mk_native("captureStream", n_elem_null_method);

    *handled = 0;
    return v_undef();
}

static int dom_elem_set(JsObj *o, const char *name, JsVal val)
{
    int node = o->index;
    if (node <= 0 && node != 0)
        return 0;
    JsVal s = to_strv(val);
    const char *sv = (s.t == JV_STR && s.u.s) ? s.u.s->s : "";
    int sl = (s.t == JV_STR && s.u.s) ? s.u.s->len : 0;

    if (strcmp(name, "textContent") == 0 || strcmp(name, "innerText") == 0 ||
        strcmp(name, "nodeValue") == 0 || strcmp(name, "data") == 0) {
        if (html_dom_type(node) == 2) {
            html_dom_set_text(node, sv, sl);
            return 1;
        }
        html_dom_clear_children(node);
        if (sl > 0) {
            int t = html_dom_create(2, 0);
            if (t >= 0) {
                html_dom_set_text(t, sv, sl);
                html_dom_append(node, t);
            }
        }
        return 1;
    }
    if (strcmp(name, "innerHTML") == 0) {
        html_dom_set_html(node, sv, sl);
        return 1;
    }
    if (strcmp(name, "outerHTML") == 0) {
        /* Replace the node in its parent with the parsed fragment. */
        int parent = html_dom_parent(node);
        if (parent < 0)
            return 1;
        int frag = html_dom_create(1, "#fragment");
        if (frag < 0)
            return 1;
        html_dom_set_html(frag, sv, sl);
        html_dom_insert(parent, frag, node);
        int c = html_dom_first_child(frag);
        while (c >= 0) {
            int nxt = html_dom_next(c);
            html_dom_insert(parent, c, node);
            c = nxt;
        }
        html_dom_remove(node);
        return 1;
    }
    if (strcmp(name, "id") == 0) {
        html_dom_set_attr(node, "id", sv);
        return 1;
    }
    if (strcmp(name, "className") == 0) {
        if (sl > 0) html_dom_set_attr(node, "class", sv);
        else html_dom_remove_attr(node, "class");
        return 1;
    }
    if (strcmp(name, "style") == 0) {
        if (val.t == JV_STR || val.t == JV_NUM) {
            html_dom_set_attr(node, "style", sv);
            return 1;
        }
        return 1;
    }
    if (strcmp(name, "value") == 0) {
        html_dom_set_value(node, sv);
        return 1;
    }
    if (strcmp(name, "width") == 0 || strcmp(name, "height") == 0) {
        char nb[24];
        i64_text(to_num(val), nb);
        html_dom_set_attr(node, name, nb);
        return 1;
    }
    if (strcmp(name, "scrollTop") == 0 || strcmp(name, "scrollLeft") == 0) {
        raw_set(o, name, val);
        return 1;
    }
    if (dom_prop_is_bool(name)) {
        const char *an = dom_attr_for_prop(name);
        if (strcmp(name, "defaultChecked") == 0) an = "checked";
        if (strcmp(name, "defaultSelected") == 0) an = "selected";
        if (truthy(val)) html_dom_set_attr(node, an, "");
        else html_dom_remove_attr(node, an);
        return 1;
    }
    for (int i = 0; dom_attr_props[i]; i++) {
        if (strcmp(dom_attr_props[i], name) == 0) {
            const char *an = dom_attr_for_prop(name);
            if (strcmp(name, "for") == 0) an = "for";
            if (strcmp(name, "form") == 0) an = "form";
            html_dom_set_attr(node, an, sv);
            return 1;
        }
    }
    if (strcmp(name, "dataset") == 0)
        return 1;
    if (strcmp(name, "files") == 0)
        return 1;
    return 0;
}

static JsVal dom_style_get_prop(JsObj *o, const char *name)
{
    if (strcmp(name, "setProperty") == 0)
        return mk_native("setProperty", n_style_set_property);
    if (strcmp(name, "getPropertyValue") == 0)
        return mk_native("getPropertyValue", n_style_get_property);
    if (strcmp(name, "removeProperty") == 0)
        return mk_native("removeProperty", n_style_remove_property);
    if (strcmp(name, "cssText") == 0) {
        dom_attr_str(o->index, "style", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    char prop[96];
    if (!dom_camel_to_kebab(name, prop, sizeof(prop)))
        return v_str("");
    dom_style_get(o->index, prop, dom_tmp, sizeof(dom_tmp));
    return v_str(dom_tmp);
}

static int dom_style_set_prop(JsObj *o, const char *name, JsVal val)
{
    if (strcmp(name, "cssText") == 0) {
        JsVal s = to_strv(val);
        const char *sv = (s.t == JV_STR && s.u.s) ? s.u.s->s : "";
        if (sv[0]) html_dom_set_attr(o->index, "style", sv);
        else html_dom_remove_attr(o->index, "style");
        return 1;
    }
    char prop[96];
    if (!dom_camel_to_kebab(name, prop, sizeof(prop)))
        return 1;
    JsVal s = to_strv(val);
    const char *sv = (s.t == JV_STR && s.u.s) ? s.u.s->s : "";
    if (val.t == JV_NULL || val.t == JV_UNDEF)
        sv = "";
    dom_style_set(o->index, prop, sv);
    return 1;
}

static JsVal dom_classlist_get(JsObj *o, const char *name)
{
    int node = o->index;
    if (strcmp(name, "add") == 0) return mk_native("add", n_cls_add);
    if (strcmp(name, "remove") == 0) return mk_native("remove", n_cls_remove);
    if (strcmp(name, "toggle") == 0) return mk_native("toggle", n_cls_toggle);
    if (strcmp(name, "contains") == 0) return mk_native("contains", n_cls_contains);
    if (strcmp(name, "replace") == 0) return mk_native("replace", n_cls_replace);
    if (strcmp(name, "item") == 0) return mk_native("item", n_cls_item);
    if (strcmp(name, "toString") == 0) {
        dom_attr_str(node, "class", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "value") == 0) {
        dom_attr_str(node, "class", dom_tmp, sizeof(dom_tmp));
        return v_str(dom_tmp);
    }
    if (strcmp(name, "length") == 0) {
        dom_attr_str(node, "class", dom_cls_buf, sizeof(dom_cls_buf));
        int i = 0, n = 0;
        while (dom_cls_buf[i]) {
            while (dom_cls_buf[i] && dom_ws(dom_cls_buf[i]))
                i++;
            if (!dom_cls_buf[i])
                break;
            while (dom_cls_buf[i] && !dom_ws(dom_cls_buf[i]))
                i++;
            n++;
        }
        return v_num(n);
    }
    return v_undef();
}

static void dom_dataset_key(const char *name, char *out, int max)
{
    int n = 0;
    const char *pre = "data-";
    while (*pre && n < max - 1)
        out[n++] = *pre++;
    for (int i = 0; name[i] && n < max - 2; i++) {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') {
            out[n++] = '-';
            out[n++] = (char)(c + 32);
        } else {
            out[n++] = c;
        }
    }
    out[n] = 0;
}

static JsVal dom_dataset_get(JsObj *o, const char *name)
{
    char key[128];
    dom_dataset_key(name, key, sizeof(key));
    dom_attr_str(o->index, key, dom_tmp, sizeof(dom_tmp));
    if (html_dom_has_attr(o->index, key))
        return v_str(dom_tmp);
    return v_undef();
}

static void dom_dataset_set(JsObj *o, const char *name, JsVal val)
{
    char key[128];
    dom_dataset_key(name, key, sizeof(key));
    if (val.t == JV_NULL || val.t == JV_UNDEF)
        html_dom_remove_attr(o->index, key);
    else {
        JsVal s = to_strv(val);
        html_dom_set_attr(o->index, key,
                          (s.t == JV_STR && s.u.s) ? s.u.s->s : "");
    }
}

/* ---- document and window property access ---------------------------------- */

static JsVal dom_doc_title_get(void)
{
    int t = html_dom_query(0, "title");
    if (t < 0)
        return v_str("");
    html_dom_all_text(t, dom_tmp, sizeof(dom_tmp));
    return v_str(dom_tmp);
}

static void dom_doc_title_set(const char *s, int n)
{
    int t = html_dom_query(0, "title");
    if (t < 0) {
        int head = html_dom_query(0, "head");
        if (head < 0)
            head = html_dom_query(0, "html");
        if (head < 0)
            return;
        t = html_dom_create(1, "title");
        if (t < 0)
            return;
        html_dom_append(head, t);
    }
    html_dom_clear_children(t);
    if (n > 0) {
        int tx = html_dom_create(2, 0);
        if (tx >= 0) {
            html_dom_set_text(tx, s, n);
            html_dom_append(t, tx);
        }
    }
}

static JsVal dom_query_build(int root, const char *sel)
{
    JsVal arr = make_array_val();
    int n = html_dom_query_list(root, sel, dom_qbuf, 1024);
    for (int i = 0; i < n; i++)
        array_put(arr, dom_mk_node(dom_qbuf[i]));
    return arr;
}

static void dispatch_event(int node, const char *type, int bubbles);

static JsVal dom_doc_get(const char *name, int *handled)
{
    *handled = 1;
    if (strcmp(name, "getElementById") == 0)
        return mk_native("getElementById", n_doc_getbyid);
    if (strcmp(name, "createElement") == 0)
        return mk_native("createElement", n_doc_create);
    if (strcmp(name, "createElementNS") == 0)
        return mk_native("createElementNS", n_doc_create_ns);
    if (strcmp(name, "createTextNode") == 0)
        return mk_native("createTextNode", n_doc_create_text);
    if (strcmp(name, "createDocumentFragment") == 0)
        return mk_native("createDocumentFragment", n_doc_create_frag);
    if (strcmp(name, "createComment") == 0)
        return mk_native("createComment", n_doc_create_comment);
    if (strcmp(name, "querySelector") == 0)
        return mk_native("querySelector", n_doc_query);
    if (strcmp(name, "querySelectorAll") == 0)
        return mk_native("querySelectorAll", n_doc_query_all);
    if (strcmp(name, "getElementsByClassName") == 0)
        return mk_native("getElementsByClassName", n_doc_get_by_class);
    if (strcmp(name, "getElementsByTagName") == 0)
        return mk_native("getElementsByTagName", n_doc_get_by_tag);
    if (strcmp(name, "getElementsByName") == 0)
        return mk_native("getElementsByName", n_doc_get_by_name);
    if (strcmp(name, "addEventListener") == 0)
        return mk_native("addEventListener", n_elem_add_event);
    if (strcmp(name, "removeEventListener") == 0)
        return mk_native("removeEventListener", n_elem_remove_event);
    if (strcmp(name, "dispatchEvent") == 0)
        return mk_native("dispatchEvent", n_elem_dispatch_event);
    if (strcmp(name, "contains") == 0)
        return mk_native("contains", n_elem_contains);
    if (strcmp(name, "hasFocus") == 0)
        return mk_native("hasFocus", n_true_method);
    if (strcmp(name, "exitFullscreen") == 0 ||
        strcmp(name, "exitPictureInPicture") == 0 ||
        strcmp(name, "webkitExitFullscreen") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "execCommand") == 0)
        return mk_native("execCommand", n_false_method);
    if (strcmp(name, "write") == 0 || strcmp(name, "writeln") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "documentElement") == 0) {
        int n = html_dom_query(0, "html");
        return dom_mk_node(n);
    }
    if (strcmp(name, "body") == 0)
        return dom_mk_node(html_dom_query(0, "body"));
    if (strcmp(name, "head") == 0)
        return dom_mk_node(html_dom_query(0, "head"));
    if (strcmp(name, "fonts") == 0) {
        JsObj *f = mk_obj(KJ_PLAIN);
        if (f) {
            raw_set(f, "ready", v_obj(mk_obj(KJ_PLAIN)));
            raw_set(f, "add", mk_native("add", n_elem_noop));
            raw_set(f, "load", mk_native("load", n_elem_noop));
            raw_set(f, "check", mk_native("check", n_true_method));
        }
        return f ? v_obj(f) : v_null();
    }
    if (strcmp(name, "currentScript") == 0)
        return v_null();
    if (strcmp(name, "title") == 0)
        return dom_doc_title_get();
    if (strcmp(name, "readyState") == 0)
        return v_str("complete");
    if (strcmp(name, "visibilityState") == 0)
        return v_str("visible");
    if (strcmp(name, "hidden") == 0)
        return v_bool(0);
    if (strcmp(name, "fullscreenEnabled") == 0 ||
        strcmp(name, "webkitFullscreenEnabled") == 0)
        return v_bool(1);
    if (strcmp(name, "fullscreenElement") == 0 ||
        strcmp(name, "webkitFullscreenElement") == 0)
        return v_null();
    if (strcmp(name, "hasFocus") == 0)
        return mk_native("hasFocus", n_true_method);
    if (strcmp(name, "activeElement") == 0) {
        if (dom_focus_node > 0)
            return dom_mk_node(dom_focus_node);
        return dom_mk_node(html_dom_query(0, "body"));
    }
    if (strcmp(name, "cookie") == 0)
        return v_str("");
    if (strcmp(name, "nodeType") == 0)
        return v_num(9);
    if (strcmp(name, "nodeName") == 0)
        return v_str("#document");
    if (strcmp(name, "defaultView") == 0)
        return dom_win_obj ? v_obj(dom_win_obj) : v_null();
    if (strcmp(name, "fullscreenElement") == 0 ||
        strcmp(name, "pictureInPictureElement") == 0 ||
        strcmp(name, "webkitFullscreenElement") == 0 ||
        strcmp(name, "scripts") == 0)
        return v_null();
    if (strcmp(name, "pictureInPictureEnabled") == 0)
        return v_bool(0);
    if (strcmp(name, "fonts") == 0) {
        JsObj *f = mk_obj(KJ_PLAIN);
        if (f)
            raw_set(f, "ready", v_undef());
        return f ? v_obj(f) : v_null();
    }
    if (strcmp(name, "styleSheets") == 0)
        return make_array_val();
    *handled = 0;
    return v_undef();
}

static void dom_doc_set(const char *name, JsVal val)
{
    if (strcmp(name, "title") == 0) {
        JsVal s = to_strv(val);
        if (s.t == JV_STR && s.u.s)
            dom_doc_title_set(s.u.s->s, s.u.s->len);
    }
}

static JsVal n_true_method(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_bool(1);
}

static JsVal n_false_method(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_bool(0);
}

static JsVal n_elem_attach_shadow(JsVal t, JsVal *a, int c)
{
    (void)a; (void)c;
    int host = dom_this_node(t);
    if (host < 0) return v_null();
    int sh = html_dom_create(1, "div");
    if (sh < 0) return v_null();
    html_dom_append(host, sh);
    JsVal sr = dom_mk_node(sh);
    if (sr.t == JV_OBJ && sr.u.o) {
        raw_set(sr.u.o, "mode", v_str("open"));
        if (t.t == JV_OBJ && t.u.o)
            raw_set(t.u.o, "shadowRoot", sr);
    }
    return sr;
}

static JsVal n_elem_noop(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_undef();
}

static JsVal n_crypto_randomuuid(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_str("00000000-0000-4000-8000-000000000000");
}

static JsVal n_crypto_getrandomvalues(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return (c > 0) ? a[0] : v_undef();
}

static JsVal n_headers_ctor(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    raw_set(o, "get", mk_native("get", n_elem_null_method));
    raw_set(o, "set", mk_native("set", n_elem_noop));
    raw_set(o, "append", mk_native("append", n_elem_noop));
    raw_set(o, "has", mk_native("has", n_false_method));
    raw_set(o, "delete", mk_native("delete", n_elem_noop));
    return v_obj(o);
}

static JsVal n_abortcontroller_ctor(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    JsObj *sig = mk_obj(KJ_PLAIN);
    if (sig) {
        raw_set(sig, "aborted", v_bool(0));
        raw_set(sig, "addEventListener", mk_native("addEventListener", n_elem_add_event));
        raw_set(sig, "removeEventListener", mk_native("removeEventListener", n_elem_remove_event));
    }
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    if (sig) raw_set(o, "signal", v_obj(sig));
    raw_set(o, "abort", mk_native("abort", n_elem_noop));
    return v_obj(o);
}

static JsVal n_event_ctor(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    const char *type = (c > 0 && a[0].t == JV_STR && a[0].u.s) ? a[0].u.s->s : "";
    raw_set(o, "type", v_str(type));
    raw_set(o, "bubbles", v_bool(0));
    raw_set(o, "cancelable", v_bool(0));
    raw_set(o, "defaultPrevented", v_bool(0));
    raw_set(o, "target", v_null());
    raw_set(o, "currentTarget", v_null());
    raw_set(o, "preventDefault", mk_native("preventDefault", n_elem_noop));
    raw_set(o, "stopPropagation", mk_native("stopPropagation", n_elem_noop));
    raw_set(o, "stopImmediatePropagation", mk_native("stopImmediatePropagation", n_elem_noop));
    return v_obj(o);
}

static JsVal n_customevent_ctor(JsVal t, JsVal *a, int c)
{
    JsVal e = n_event_ctor(t, a, c);
    if (e.t == JV_OBJ && e.u.o) {
        JsVal detail = (c > 1) ? a[1] : v_undef();
        if (detail.t == JV_OBJ && detail.u.o) {
            JsVal d = raw_get(detail.u.o, "detail");
            if (d.t != JV_UNDEF) detail = d;
        }
        raw_set(e.u.o, "detail", detail);
    }
    return e;
}

static JsVal n_blob_ctor(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    raw_set(o, "size", v_num(0));
    raw_set(o, "type", v_str(""));
    return v_obj(o);
}

static JsVal n_formdata_ctor(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    raw_set(o, "append", mk_native("append", n_elem_noop));
    raw_set(o, "get", mk_native("get", n_elem_null_method));
    raw_set(o, "getAll", mk_native("getAll", n_elem_noop));
    raw_set(o, "has", mk_native("has", n_false_method));
    raw_set(o, "delete", mk_native("delete", n_elem_noop));
    return v_obj(o);
}

static JsVal n_url_createobjecturl(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_str("blob:revertical");
}

static JsVal n_window_matchmedia(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsObj *mql = mk_obj(KJ_PLAIN);
    if (!mql) return v_null();
    raw_set(mql, "matches", v_bool(1));
    raw_set(mql, "media", (c > 0 && a[0].t == JV_STR && a[0].u.s) ? v_str(a[0].u.s->s) : v_str("all"));
    raw_set(mql, "addEventListener", mk_native("addEventListener", n_elem_add_event));
    raw_set(mql, "removeEventListener", mk_native("removeEventListener", n_elem_remove_event));
    raw_set(mql, "addListener", mk_native("addListener", n_elem_noop));
    raw_set(mql, "removeListener", mk_native("removeListener", n_elem_noop));
    raw_set(mql, "dispatchEvent", mk_native("dispatchEvent", n_elem_dispatch_event));
    return v_obj(mql);
}

static JsVal n_elem_null_method(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_null();
}

static JsVal dom_window_get(const char *name, int *handled)
{
    *handled = 1;
    if (strcmp(name, "addEventListener") == 0)
        return mk_native("addEventListener", n_elem_add_event);
    if (strcmp(name, "removeEventListener") == 0)
        return mk_native("removeEventListener", n_elem_remove_event);
    if (strcmp(name, "dispatchEvent") == 0)
        return mk_native("dispatchEvent", n_elem_dispatch_event);
    if (strcmp(name, "document") == 0)
        return dom_doc_obj ? v_obj(dom_doc_obj) : v_null();
    if (strcmp(name, "innerWidth") == 0)
        return v_num(html_page.width > 0 ? html_page.width : 800);
    if (strcmp(name, "innerHeight") == 0)
        return v_num(html_page.height > 0 ? html_page.height : 600);
    if (strcmp(name, "outerWidth") == 0)
        return v_num(html_page.width > 0 ? html_page.width : 800);
    if (strcmp(name, "outerHeight") == 0)
        return v_num(html_page.height > 0 ? html_page.height : 600);
    if (strcmp(name, "devicePixelRatio") == 0)
        return v_num(1);
    if (strcmp(name, "matchMedia") == 0)
        return mk_native("matchMedia", n_window_matchmedia);
    if (strcmp(name, "scrollX") == 0 || strcmp(name, "scrollY") == 0 ||
        strcmp(name, "pageXOffset") == 0 || strcmp(name, "pageYOffset") == 0)
        return v_num(0);
    if (strcmp(name, "scrollTo") == 0 || strcmp(name, "scrollBy") == 0)
        return mk_native(name, n_elem_noop);
    if (strcmp(name, "screen") == 0) {
        JsObj *s = mk_obj(KJ_PLAIN);
        if (!s) return v_null();
        raw_set(s, "width", v_num(html_page.width > 0 ? html_page.width : 1280));
        raw_set(s, "height", v_num(html_page.height > 0 ? html_page.height : 720));
        raw_set(s, "availWidth", v_num(html_page.width > 0 ? html_page.width : 1280));
        raw_set(s, "availHeight", v_num(html_page.height > 0 ? html_page.height : 720));
        raw_set(s, "colorDepth", v_num(24));
        return v_obj(s);
    }
    if (strcmp(name, "performance") == 0) {
        JsObj *p = mk_obj(KJ_PLAIN);
        if (!p) return v_null();
        raw_set(p, "now", mk_native("now", n_perf_now));
        return v_obj(p);
    }
    /* globals such as location, console, timers and user functions are
       reachable through window.* as well as bare. */
    JsVal v = raw_get(dom_win_obj, name);
    if (v.t != JV_UNDEF)
        return v;
    *handled = 0;
    return v_undef();
}

static void dom_window_set(const char *name, JsVal val)
{
    raw_set(dom_win_obj, name, val);
    if (globals)
        env_define(globals, name, val);
}

static JsVal n_perf_now(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_num((i64)timer_ms());
}

/* ---- DOM natives ---------------------------------------------------------- */

static int dom_this_node(JsVal thisv)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return -1;
    if (thisv.u.o->kind == KJ_ELEMENT)
        return thisv.u.o->index;
    if (thisv.u.o->kind == KJ_DOC)
        return 0;
    if (thisv.u.o->kind == KJ_WINDOW)
        return -2;                 /* window maps to -1 in event paths */
    return -1;
}

static JsVal n_doc_getbyid(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal idv = to_strv(arg(args, argc, 0));
    if (idv.t != JV_STR || !idv.u.s)
        return v_null();
    int n = html_dom_find_id(idv.u.s->s);
    if (n < 0)
        return v_null();
    return dom_mk_node(n);
}

static JsVal n_doc_query(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s)
        return v_null();
    int n = html_dom_query(0, s.u.s->s);
    return dom_mk_node(n);
}

static JsVal n_doc_query_all(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s)
        return make_array_val();
    return dom_query_build(0, s.u.s->s);
}

static JsVal n_elem_query(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node < 0 || s.t != JV_STR || !s.u.s)
        return v_null();
    int n = html_dom_query(node, s.u.s->s);
    return dom_mk_node(n);
}

static JsVal n_elem_query_all(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node < 0 || s.t != JV_STR || !s.u.s)
        return make_array_val();
    return dom_query_build(node, s.u.s->s);
}

static JsVal n_doc_get_by_class(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s || !s.u.s->s[0])
        return make_array_val();
    char sel[256];
    if (s.u.s->len > 240)
        return make_array_val();
    sel[0] = '.';
    for (int i = 0; i < s.u.s->len; i++)
        sel[i + 1] = s.u.s->s[i];
    sel[s.u.s->len + 1] = 0;
    return dom_query_build(0, sel);
}

static JsVal n_elem_get_by_class(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node < 0 || s.t != JV_STR || !s.u.s || !s.u.s->s[0])
        return make_array_val();
    char sel[256];
    if (s.u.s->len > 240)
        return make_array_val();
    sel[0] = '.';
    for (int i = 0; i < s.u.s->len; i++)
        sel[i + 1] = s.u.s->s[i];
    sel[s.u.s->len + 1] = 0;
    return dom_query_build(node, sel);
}

static JsVal n_doc_get_by_tag(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s || !s.u.s->s[0])
        return make_array_val();
    return dom_query_build(0, s.u.s->s);
}

static JsVal n_elem_get_by_tag(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node < 0 || s.t != JV_STR || !s.u.s || !s.u.s->s[0])
        return make_array_val();
    return dom_query_build(node, s.u.s->s);
}

static JsVal n_doc_get_by_name(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    JsVal arr = make_array_val();
    if (s.t != JV_STR || !s.u.s)
        return arr;
    for (int i = 1; i < html_dom_count(); i++) {
        if (html_dom_type(i) != 1)
            continue;
        char v[128];
        if (html_dom_get_attr(i, "name", v, sizeof(v)) &&
            strcmp(v, s.u.s->s) == 0)
            array_put(arr, dom_mk_node(i));
    }
    return arr;
}

static JsVal n_doc_create(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal tag = to_strv(arg(args, argc, 0));
    if (tag.t != JV_STR || !tag.u.s)
        return v_null();
    char t[16];
    dom_copy_n(t, tag.u.s->s, sizeof(t));
    int n = html_dom_create(1, t);
    if (n < 0)
        return v_null();
    return dom_mk_node(n);
}

static JsVal n_doc_create_ns(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal tag = to_strv(arg(args, argc, 1));
    if (tag.t != JV_STR || !tag.u.s)
        return v_null();
    char t[16];
    dom_copy_n(t, tag.u.s->s, sizeof(t));
    int n = html_dom_create(1, t);
    if (n < 0)
        return v_null();
    return dom_mk_node(n);
}

static JsVal n_doc_create_text(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    int n = html_dom_create(2, 0);
    if (n < 0)
        return v_null();
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t == JV_STR && s.u.s)
        html_dom_set_text(n, s.u.s->s, s.u.s->len);
    return dom_mk_node(n);
}

static JsVal n_doc_create_frag(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv; (void)args; (void)argc;
    int n = html_dom_create(1, "#fragment");
    if (n < 0)
        return v_null();
    return dom_mk_node(n);
}

static JsVal n_doc_create_comment(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv; (void)args; (void)argc;
    int n = html_dom_create(2, 0);
    if (n < 0)
        return v_null();
    return dom_mk_node(n);
}

/* Turn a string argument into a detached text node and append it. */
static int dom_append_value(int parent, JsVal child)
{
    if (parent < 0)
        return -1;
    if (child.t == JV_OBJ && child.u.o && child.u.o->kind == KJ_ELEMENT) {
        int cn = child.u.o->index;
        if (html_dom_type(cn) != 1 && html_dom_type(cn) != 2)
            return -1;
        if (node_tag_is_frag(cn)) {
            int c = html_dom_first_child(cn);
            while (c >= 0) {
                int nxt = html_dom_next(c);
                html_dom_append(parent, c);
                c = nxt;
            }
            return cn;
        }
        html_dom_append(parent, cn);
        return cn;
    }
    if (child.t == JV_NULL || child.t == JV_UNDEF)
        return -1;
    JsVal s = to_strv(child);
    int t = html_dom_create(2, 0);
    if (t < 0)
        return -1;
    if (s.t == JV_STR && s.u.s)
        html_dom_set_text(t, s.u.s->s, s.u.s->len);
    html_dom_append(parent, t);
    return t;
}

static int dom_insert_value(int parent, JsVal child, int before)
{
    if (parent < 0)
        return -1;
    int target = before;
    if (child.t == JV_OBJ && child.u.o && child.u.o->kind == KJ_ELEMENT) {
        int cn = child.u.o->index;
        if (node_tag_is_frag(cn)) {
            int c = html_dom_first_child(cn);
            while (c >= 0) {
                int nxt = html_dom_next(c);
                html_dom_insert(parent, c, target);
                c = nxt;
            }
            return cn;
        }
        if (before >= 0)
            html_dom_insert(parent, cn, before);
        else
            html_dom_append(parent, cn);
        return cn;
    }
    JsVal s = to_strv(child);
    int t = html_dom_create(2, 0);
    if (t < 0)
        return -1;
    if (s.t == JV_STR && s.u.s)
        html_dom_set_text(t, s.u.s->s, s.u.s->len);
    if (before >= 0)
        html_dom_insert(parent, t, before);
    else
        html_dom_append(parent, t);
    return t;
}

static JsVal n_elem_append_child(JsVal thisv, JsVal *args, int argc)
{
    int parent = dom_this_node(thisv);
    if (parent < 0)
        return v_undef();
    JsVal child = arg(args, argc, 0);
    int cn = dom_append_value(parent, child);
    if (cn > 0) js_after_append(cn);
    return child;
}

static JsVal n_elem_insert_before(JsVal thisv, JsVal *args, int argc)
{
    int parent = dom_this_node(thisv);
    if (parent < 0)
        return v_undef();
    JsVal child = arg(args, argc, 0);
    JsVal ref = arg(args, argc, 1);
    int before = -1;
    if (ref.t == JV_OBJ && ref.u.o && ref.u.o->kind == KJ_ELEMENT)
        before = ref.u.o->index;
    int cn2 = dom_insert_value(parent, child, before);
    if (cn2 > 0) js_after_append(cn2);
    return child;
}

static JsVal n_elem_remove_child(JsVal thisv, JsVal *args, int argc)
{
    int parent = dom_this_node(thisv);
    JsVal child = arg(args, argc, 0);
    if (parent < 0 || child.t != JV_OBJ || !child.u.o ||
        child.u.o->kind != KJ_ELEMENT)
        return v_null();
    int cn = child.u.o->index;
    if (html_dom_parent(cn) == parent)
        html_dom_remove(cn);
    return child;
}

static JsVal n_elem_replace_child(JsVal thisv, JsVal *args, int argc)
{
    int parent = dom_this_node(thisv);
    JsVal nw = arg(args, argc, 0);
    JsVal old = arg(args, argc, 1);
    if (parent < 0 || old.t != JV_OBJ || !old.u.o ||
        old.u.o->kind != KJ_ELEMENT)
        return v_null();
    int on = old.u.o->index;
    dom_insert_value(parent, nw, on);
    if (html_dom_parent(on) == parent)
        html_dom_remove(on);
    return old;
}

static JsVal n_elem_clone(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node < 0)
        return v_null();
    int deep = argc > 0 ? truthy(args[0]) : 0;
    int n = html_dom_clone(node, deep);
    return dom_mk_node(n);
}

static JsVal n_elem_contains(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node < 0)
        return v_bool(0);
    if (node == -2)
        node = 0;
    JsVal other = arg(args, argc, 0);
    if (other.t != JV_OBJ || !other.u.o)
        return v_bool(0);
    int on = -1;
    if (other.u.o->kind == KJ_ELEMENT)
        on = other.u.o->index;
    else if (other.u.o->kind == KJ_DOC)
        on = 0;
    if (on < 0)
        return v_bool(0);
    for (int p = on; p >= 0; p = html_dom_parent(p)) {
        if (p == node)
            return v_bool(1);
        if (p == 0)
            break;
    }
    return v_bool(0);
}

static JsVal n_elem_append_many(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    for (int i = 0; i < argc; i++)
        dom_append_value(node, args[i]);
    return v_undef();
}

static JsVal n_elem_prepend_many(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node < 0)
        return v_undef();
    int before = html_dom_first_child(node);
    for (int i = 0; i < argc; i++)
        dom_insert_value(node, args[i], before);
    return v_undef();
}

static JsVal n_elem_remove(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    if (node > 0)
        html_dom_remove(node);
    return v_undef();
}

static JsVal n_elem_replace_children(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node < 0)
        return v_undef();
    html_dom_clear_children(node);
    for (int i = 0; i < argc; i++)
        dom_append_value(node, args[i]);
    return v_undef();
}

static JsVal n_elem_replace_with(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node <= 0)
        return v_undef();
    int parent = html_dom_parent(node);
    if (parent < 0)
        return v_undef();
    for (int i = 0; i < argc; i++)
        dom_insert_value(parent, args[i], node);
    html_dom_remove(node);
    return v_undef();
}

static JsVal n_elem_before(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node <= 0)
        return v_undef();
    int parent = html_dom_parent(node);
    for (int i = 0; i < argc; i++)
        dom_insert_value(parent, args[i], node);
    return v_undef();
}

static JsVal n_elem_after(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    if (node <= 0)
        return v_undef();
    int parent = html_dom_parent(node);
    int before = html_dom_next(node);
    while (before >= 0 && html_dom_type(before) != 1 &&
           html_dom_type(before) != 2)
        before = html_dom_next(before);
    for (int i = 0; i < argc; i++)
        dom_insert_value(parent, args[i], before);
    return v_undef();
}

static JsVal n_elem_get_attr(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal nm = to_strv(arg(args, argc, 0));
    if (node < 0 || nm.t != JV_STR || !nm.u.s)
        return v_null();
    dom_attr_str(node, nm.u.s->s, dom_tmp, sizeof(dom_tmp));
    if (!html_dom_has_attr(node, nm.u.s->s))
        return v_null();
    return v_str(dom_tmp);
}

static JsVal n_elem_set_attr(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal nm = to_strv(arg(args, argc, 0));
    JsVal v = to_strv(arg(args, argc, 1));
    if (node < 0 || nm.t != JV_STR || !nm.u.s)
        return v_undef();
    html_dom_set_attr(node, nm.u.s->s,
                      (v.t == JV_STR && v.u.s) ? v.u.s->s : "");
    return v_undef();
}

static JsVal n_elem_remove_attr(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal nm = to_strv(arg(args, argc, 0));
    if (node < 0 || nm.t != JV_STR || !nm.u.s)
        return v_undef();
    html_dom_remove_attr(node, nm.u.s->s);
    return v_undef();
}

static JsVal n_elem_has_attr(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal nm = to_strv(arg(args, argc, 0));
    if (node < 0 || nm.t != JV_STR || !nm.u.s)
        return v_bool(0);
    return v_bool(html_dom_has_attr(node, nm.u.s->s));
}

static JsVal n_elem_toggle_attr(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal nm = to_strv(arg(args, argc, 0));
    if (node < 0 || nm.t != JV_STR || !nm.u.s)
        return v_bool(0);
    if (html_dom_has_attr(node, nm.u.s->s)) {
        html_dom_remove_attr(node, nm.u.s->s);
        return v_bool(0);
    }
    html_dom_set_attr(node, nm.u.s->s, "");
    return v_bool(1);
}

static JsVal n_elem_attr_names(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    JsVal arr = make_array_val();
    if (node < 0)
        return arr;
    int n = html_dom_attr_count(node);
    for (int i = 0; i < n; i++) {
        char nm[96], vl[16];
        if (html_dom_attr_at(node, i, nm, sizeof(nm), vl, sizeof(vl)))
            array_put(arr, v_str(nm));
    }
    return arr;
}

static JsVal n_elem_closest(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node < 0 || s.t != JV_STR || !s.u.s)
        return v_null();
    for (int p = node; p > 0; p = html_dom_parent(p))
        if (html_dom_matches(p, s.u.s->s))
            return dom_mk_node(p);
    return v_null();
}

static JsVal n_elem_matches(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal s = to_strv(arg(args, argc, 0));
    if (node <= 0 || s.t != JV_STR || !s.u.s)
        return v_bool(0);
    return v_bool(html_dom_matches(node, s.u.s->s));
}

static JsVal n_elem_rect(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    int x = 0, y = 0, w = 0, h = 0;
    if (node > 0)
        html_dom_box(node, &x, &y, &w, &h);
    JsObj *r = mk_obj(KJ_PLAIN);
    if (!r)
        return v_null();
    raw_set(r, "x", v_num(x));
    raw_set(r, "y", v_num(y));
    raw_set(r, "left", v_num(x));
    raw_set(r, "top", v_num(y));
    raw_set(r, "width", v_num(w));
    raw_set(r, "height", v_num(h));
    raw_set(r, "right", v_num(x + w));
    raw_set(r, "bottom", v_num(y + h));
    return v_obj(r);
}

static JsVal n_elem_focus(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    if (node > 0) {
        dom_focus_node = node;
        dispatch_event(node, "focus", 0);
    }
    return v_undef();
}

static JsVal n_elem_blur(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    if (node > 0) {
        if (dom_focus_node == node)
            dom_focus_node = 0;
        dispatch_event(node, "blur", 0);
    }
    return v_undef();
}

static JsVal n_elem_click(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    if (node > 0) {
        if (dom_streq(html_dom_tag(node), "input")) {
            char tp[24];
            dom_attr_str(node, "type", tp, sizeof(tp));
            if (dom_ci_eq(tp, "checkbox")) {
                if (html_dom_has_attr(node, "checked"))
                    html_dom_remove_attr(node, "checked");
                else
                    html_dom_set_attr(node, "checked", "");
            }
        }
        dispatch_event(node, "click", 1);
    }
    return v_undef();
}

static JsVal n_elem_submit(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    int node = dom_this_node(thisv);
    if (node > 0)
        dispatch_event(node, "submit", 1);
    return v_undef();
}

static JsVal n_elem_dispatch_event(JsVal thisv, JsVal *args, int argc)
{
    int node = dom_this_node(thisv);
    JsVal ev = arg(args, argc, 0);
    if (node == -2) node = -1;
    if (ev.t != JV_OBJ || !ev.u.o)
        return v_bool(1);
    JsVal tv = raw_get(ev.u.o, "type");
    if (tv.t != JV_STR || !tv.u.s)
        return v_bool(1);
    dispatch_event_obj(node, tv.u.s->s, ev, 1);
    JsVal dv = raw_get(ev.u.o, "defaultPrevented");
    return v_bool(!(dv.t == JV_BOOL && dv.u.b));
}

/* ---- style method natives -------------------------------------------------- */

static JsVal n_style_set_property(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_undef();
    int node = thisv.u.o->index;
    JsVal p = to_strv(arg(args, argc, 0));
    JsVal v = to_strv(arg(args, argc, 1));
    if (p.t != JV_STR || !p.u.s)
        return v_undef();
    dom_style_set(node, p.u.s->s,
                  (v.t == JV_STR && v.u.s) ? v.u.s->s : "");
    return v_undef();
}

static JsVal n_style_get_property(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_str("");
    int node = thisv.u.o->index;
    JsVal p = to_strv(arg(args, argc, 0));
    if (p.t != JV_STR || !p.u.s)
        return v_str("");
    dom_style_get(node, p.u.s->s, dom_tmp, sizeof(dom_tmp));
    return v_str(dom_tmp);
}

static JsVal n_style_remove_property(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_str("");
    int node = thisv.u.o->index;
    JsVal p = to_strv(arg(args, argc, 0));
    if (p.t != JV_STR || !p.u.s)
        return v_str("");
    dom_style_get(node, p.u.s->s, dom_tmp, sizeof(dom_tmp));
    JsVal old = v_str(dom_tmp);
    dom_style_remove(node, p.u.s->s);
    return old;
}

/* ---- event methods --------------------------------------------------------- */

static JsVal n_event_prevent(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return v_undef();
    raw_set(thisv.u.o, "defaultPrevented", v_bool(1));
    raw_set(thisv.u.o, "__prevented", v_bool(1));
    return v_undef();
}

static JsVal n_event_stop(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t == JV_OBJ && thisv.u.o)
        raw_set(thisv.u.o, "__stop", v_bool(1));
    return v_undef();
}

static JsVal n_event_stop_imm(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t == JV_OBJ && thisv.u.o) {
        raw_set(thisv.u.o, "__stop", v_bool(1));
        raw_set(thisv.u.o, "__stopimm", v_bool(1));
    }
    return v_undef();
}

static JsVal n_event_path(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    JsVal arr = make_array_val();
    if (thisv.t == JV_OBJ && thisv.u.o) {
        JsVal t = raw_get(thisv.u.o, "target");
        if (t.t == JV_OBJ)
            array_put(arr, t);
    }
    return arr;
}

/* ---- canvas placeholders (Stage 6 fills these in) -------------------------- */

static JsVal n_elem_get_context(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv; (void)args; (void)argc;
    return v_null();
}

static JsVal n_elem_to_data_url(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv; (void)args; (void)argc;
    return v_str("data:,");
}

/* ---- event listeners and dispatch ----------------------------------------- */

static int dom_listener_target(JsVal thisv)
{
    if (thisv.t != JV_OBJ || !thisv.u.o)
        return -1;                 /* bare addEventListener = window */
    if (thisv.u.o->kind == KJ_ELEMENT)
        return thisv.u.o->index;
    if (thisv.u.o->kind == KJ_DOC)
        return 0;
    if (thisv.u.o->kind == KJ_WINDOW)
        return -1;
    return -1;
}

static JsVal n_elem_add_event(JsVal thisv, JsVal *args, int argc)
{
    int target = dom_listener_target(thisv);
    JsVal typev = to_strv(arg(args, argc, 0));
    JsVal fn = arg(args, argc, 1);
    if (typev.t != JV_STR || !typev.u.s || fn.t != JV_OBJ)
        return v_undef();
    int capture = 0;
    int once = 0;
    JsVal opt = arg(args, argc, 2);
    if (opt.t == JV_BOOL)
        capture = opt.u.b;
    else if (opt.t == JV_OBJ && opt.u.o) {
        JsVal c = raw_get(opt.u.o, "capture");
        JsVal o = raw_get(opt.u.o, "once");
        if (c.t == JV_BOOL) capture = c.u.b;
        if (o.t == JV_BOOL) once = o.u.b;
    }
    for (JsListener *l = listeners; l; l = l->next)
        if (l->node == target && l->capture == capture &&
            strcmp(l->type, typev.u.s->s) == 0 &&
            l->fn.t == JV_OBJ && l->fn.u.o == fn.u.o)
            return v_undef();
    JsListener *l = (JsListener *)js_alloc(sizeof(JsListener));
    if (!l)
        return v_undef();
    l->node = target;
    l->capture = (u8)capture;
    l->once = (u8)once;
    dom_copy_n(l->type, typev.u.s->s, sizeof(l->type));
    l->fn = fn;
    l->next = listeners;
    listeners = l;
    return v_undef();
}

static JsVal n_elem_remove_event(JsVal thisv, JsVal *args, int argc)
{
    int target = dom_listener_target(thisv);
    JsVal typev = to_strv(arg(args, argc, 0));
    JsVal fn = arg(args, argc, 1);
    if (typev.t != JV_STR || !typev.u.s)
        return v_undef();
    int capture = 0;
    JsVal opt = arg(args, argc, 2);
    if (opt.t == JV_BOOL) capture = opt.u.b;
    JsListener **pp = &listeners;
    while (*pp) {
        JsListener *l = *pp;
        if (l->node == target && l->capture == capture &&
            strcmp(l->type, typev.u.s->s) == 0 &&
            l->fn.t == JV_OBJ && fn.t == JV_OBJ &&
            l->fn.u.o == fn.u.o) {
            *pp = l->next;
            return v_undef();
        }
        pp = &l->next;
    }
    return v_undef();
}

static JsVal dom_make_event(const char *type, int target, int bubbles)
{
    JsObj *e = mk_obj(KJ_PLAIN);
    if (!e)
        return v_undef();
    JsVal ev = v_obj(e);
    raw_set(e, "type", v_str(type));
    JsVal tgt = target < 0
                    ? (dom_win_obj ? v_obj(dom_win_obj) : v_null())
                    : dom_mk_node(target);
    raw_set(e, "target", tgt);
    raw_set(e, "currentTarget", tgt);
    raw_set(e, "bubbles", v_bool(bubbles));
    raw_set(e, "cancelable", v_bool(1));
    raw_set(e, "defaultPrevented", v_bool(0));
    raw_set(e, "timeStamp", v_num((i64)timer_ms()));
    raw_set(e, "preventDefault", mk_native("preventDefault", n_event_prevent));
    raw_set(e, "stopPropagation", mk_native("stopPropagation", n_event_stop));
    raw_set(e, "stopImmediatePropagation",
            mk_native("stopImmediatePropagation", n_event_stop_imm));
    raw_set(e, "composedPath", mk_native("composedPath", n_event_path));
    return ev;
}

static int dom_event_stopped(JsVal ev)
{
    if (ev.t != JV_OBJ || !ev.u.o)
        return 1;
    JsVal s = raw_get(ev.u.o, "__stop");
    if (s.t == JV_BOOL && s.u.b)
        return 1;
    JsVal si = raw_get(ev.u.o, "__stopimm");
    return si.t == JV_BOOL && si.u.b;
}

static int dom_event_stopped_imm(JsVal ev)
{
    if (ev.t != JV_OBJ || !ev.u.o)
        return 1;
    JsVal si = raw_get(ev.u.o, "__stopimm");
    return si.t == JV_BOOL && si.u.b;
}

static void dom_call_handlers(int cur, const char *type, JsVal ev, int capture)
{
    if (js_failed)
        return;
    for (JsListener *l = listeners; l && !js_failed; l = l->next) {
        if (l->node != cur || strcmp(l->type, type) != 0)
            continue;
        if (l->capture != capture)
            continue;
        if (dom_event_stopped_imm(ev))
            break;
        JsVal thisv = dom_self_value(cur);
        raw_set(ev.u.o, "currentTarget", thisv);
        JsVal av[1];
        av[0] = ev;
        call_value(l->fn, thisv, av, 1);
        if (l->once) {
            /* Mark the handler as spent without disturbing the walk. */
            l->type[0] = 0;
        }
    }
}

static void dom_call_on_handler(int cur, const char *type, JsVal ev)
{
    if (js_failed || dom_event_stopped_imm(ev))
        return;
    char prop[48];
    int n = 0;
    prop[n++] = 'o';
    prop[n++] = 'n';
    for (int i = 0; type[i] && n < 46; i++)
        prop[n++] = type[i];
    prop[n] = 0;
    JsVal h = v_undef();
    if (cur > 0) {
        JsObj *w = dom_cache[cur];
        if (w)
            h = raw_get(w, prop);
    } else if (cur == 0) {
        if (dom_doc_obj)
            h = raw_get(dom_doc_obj, prop);
    } else {
        if (dom_win_obj)
            h = raw_get(dom_win_obj, prop);
        if ((h.t != JV_OBJ || !h.u.o) && globals)
            h = env_get(globals, prop);
    }
    if (h.t != JV_OBJ || !h.u.o)
        return;
    if (h.u.o->kind != KJ_FUNC && h.u.o->kind != KJ_NATIVE)
        return;
    JsVal thisv = cur < 0 ? (dom_win_obj ? v_obj(dom_win_obj) : v_null())
                          : dom_self_value(cur);
    raw_set(ev.u.o, "currentTarget", thisv);
    JsVal av[1];
    av[0] = ev;
    call_value(h, thisv, av, 1);
}

static void dom_dispatch_event_path(int node, const char *type, JsVal ev,
                                    int bubbles)
{
    int path[160];
    int np = 0;
    if (node >= 0) {
        int cur = node;
        while (cur >= 0 && np < 150) {
            path[np++] = cur;
            if (cur == 0)
                break;
            cur = html_dom_parent(cur);
        }
        if (np > 0 && path[np - 1] == 0) {
            if (np < 159)
                path[np++] = -1;
        } else if (node > 0 && np < 159) {
            path[np++] = 0;
            path[np++] = -1;
        }
    } else {
        path[np++] = -1;
    }
    /* Capture phase, from the window down to (but not including) target. */
    for (int i = np - 1; i >= 1 && !dom_event_stopped(ev); i--) {
        dom_call_handlers(path[i], type, ev, 1);
    }
    /* Target phase. */
    if (np > 0 && !dom_event_stopped(ev)) {
        dom_call_handlers(path[0], type, ev, 1);
        if (!dom_event_stopped_imm(ev)) {
            dom_call_handlers(path[0], type, ev, 0);
            dom_call_on_handler(path[0], type, ev);
        }
    }
    /* Bubble phase. */
    if (bubbles) {
        for (int i = 1; i < np && !dom_event_stopped(ev); i++) {
            dom_call_handlers(path[i], type, ev, 0);
            dom_call_on_handler(path[i], type, ev);
        }
    }
}

static void dispatch_event(int node, const char *type, int bubbles)
{
    if (js_failed)
        return;
    JsVal ev = dom_make_event(type, node, bubbles);
    if (ev.t != JV_OBJ)
        return;
    dom_dispatch_event_path(node, type, ev, bubbles);
}

static void dispatch_event_obj(int node, const char *type, JsVal ev, int bubbles)
{
    if (js_failed || ev.t != JV_OBJ)
        return;
    if (node >= 0 && raw_get(ev.u.o, "target").t == JV_UNDEF)
        raw_set(ev.u.o, "target", dom_mk_node(node));
    dom_dispatch_event_path(node, type, ev, bubbles);
}


/* ------------------------------------------------------------------------- */
/*  Runtime helpers                                                          */
/* ------------------------------------------------------------------------- */
static int js_exc;
static JsVal js_exc_val;
static int js_flow;
static JsVal js_retval;
static JsVal js_this;
static int js_depth;
static u32 js_ops;

static JsVal arg(JsVal *args, int argc, int i)
{
    return (args && i >= 0 && i < argc) ? args[i] : v_undef();
}

static JsVal mk_native(const char *name, JsNative fn)
{
    JsObj *o = mk_obj(KJ_NATIVE);
    if (!o)
        return v_null();
    o->native = fn;
    if (name)
        raw_set(o, "name", v_str(name));
    return v_obj(o);
}

static JsVal mk_native_fn(const char *name, JsNative2 fn)
{
    JsObj *o = mk_obj(KJ_NATIVE2);
    if (!o)
        return v_null();
    o->native2 = fn;
    if (name)
        raw_set(o, "name", v_str(name));
    return v_obj(o);
}

static char *i64_text(i64 v, char *buf)
{
    char rev[32];
    int rn = 0, n = 0;
    unsigned long long u;
    if (v < 0) { buf[n++] = '-'; u = (unsigned long long)(-(v + 1)) + 1; }
    else u = (unsigned long long)v;
    if (!u) rev[rn++] = '0';
    while (u) { rev[rn++] = (char)('0' + (u % 10)); u /= 10; }
    while (rn) buf[n++] = rev[--rn];
    buf[n] = 0;
    return buf;
}

static i64 to_num(JsVal v);
static JsVal to_strv(JsVal v);
static int truthy(JsVal v) { return js_truthy(v); }
static int js_truthy(JsVal v)
{
    switch (v.t) {
    case JV_UNDEF: case JV_NULL: return 0;
    case JV_BOOL: return v.u.b != 0;
    case JV_NUM: return v.u.n != 0;
    case JV_STR: return v.u.s && v.u.s->len > 0;
    default: return 1;
    }
}

static i64 parse_int_str(const char *s, int n)
{
    int i = 0, neg = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
        i++;
    if (i < n && (s[i] == '-' || s[i] == '+')) { neg = s[i] == '-'; i++; }
    int base = 10;
    if (i + 1 < n && s[i] == '0' && (s[i+1] == 'x' || s[i+1] == 'X')) { base = 16; i += 2; }
    else if (i + 1 < n && s[i] == '0' && (s[i+1] == 'b' || s[i+1] == 'B')) { base = 2; i += 2; }
    else if (i + 1 < n && s[i] == '0' && (s[i+1] == 'o' || s[i+1] == 'O')) { base = 8; i += 2; }
    i64 v = 0;
    for (; i < n; i++) {
        int d = hexval(s[i]);
        if (d < 0 || d >= base) break;
        v = v * base + d;
    }
    return neg ? -v : v;
}

static i64 to_num(JsVal v)
{
    switch (v.t) {
    case JV_NUM: return v.u.n;
    case JV_BOOL: return v.u.b ? 1 : 0;
    case JV_STR: return v.u.s ? parse_int_str(v.u.s->s, v.u.s->len) : 0;
    case JV_NULL: return 0;
    default: return 0;
    }
}

static JsVal to_strv(JsVal v)
{
    if (v.t == JV_STR) return v;
    if (v.t == JV_UNDEF) return v_str("undefined");
    if (v.t == JV_NULL) return v_str("null");
    if (v.t == JV_BOOL) return v_str(v.u.b ? "true" : "false");
    if (v.t == JV_NUM) { char b[32]; i64_text(v.u.n, b); return v_str(b); }
    if (v.t == JV_OBJ && v.u.o) {
        JsObj *o = v.u.o;
        if (o->kind == KJ_ARRAY) {
            int cap = 64, n = 0;
            for (int i = 0; i < o->arr_len; i++) cap += 24;
            char *buf = (char *)js_alloc((u32)cap);
            if (!buf) return v_str("");
            for (int i = 0; i < o->arr_len; i++) {
                if (i) buf[n++] = ',';
                JsVal e = get_index(v, i);
                if (e.t == JV_UNDEF || e.t == JV_NULL) continue;
                JsVal es = to_strv(e);
                if (es.t == JV_STR && es.u.s) {
                    if (n + es.u.s->len + 2 > cap) break;
                    for (int k = 0; k < es.u.s->len; k++) buf[n++] = es.u.s->s[k];
                }
            }
            buf[n] = 0;
            JsStr *r = make_jstr(buf, n);
            JsVal s; s.t = JV_STR; s.u.s = r; return s;
        }
        if (o->kind == KJ_REGEXP) {
            JsVal p = o->prim, f = o->prim2;
            const char *ps = (p.t == JV_STR && p.u.s) ? p.u.s->s : "";
            const char *fs = (f.t == JV_STR && f.u.s) ? f.u.s->s : "";
            char buf[256];
            int n = 0;
            buf[n++] = '/';
            for (int i = 0; ps[i] && n < 240; i++) buf[n++] = ps[i];
            buf[n++] = '/';
            for (int i = 0; fs[i] && n < 250; i++) buf[n++] = fs[i];
            buf[n] = 0;
            return v_str(buf);
        }
        if (o->kind == KJ_ERROR) {
            JsVal nm = raw_get(o, "name");
            JsVal ms = raw_get(o, "message");
            const char *ns = (nm.t == JV_STR && nm.u.s) ? nm.u.s->s : "Error";
            const char *msgs = (ms.t == JV_STR && ms.u.s) ? ms.u.s->s : "";
            char buf[256];
            int n = 0;
            while (ns[n] && n < 60) { buf[n] = ns[n]; n++; }
            if (msgs[0]) {
                if (n < 250) buf[n++] = ':';
                if (n < 250) buf[n++] = ' ';
                for (int i = 0; msgs[i] && n < 250; i++) buf[n++] = msgs[i];
            }
            buf[n] = 0;
            return v_str(buf);
        }
        JsVal ts = raw_get(o, "toString");
        if (ts.t == JV_OBJ && ts.u.o &&
            (ts.u.o->kind == KJ_FUNC || ts.u.o->kind == KJ_NATIVE)) {
            JsVal r = call_value(ts, v, 0, 0);
            if (js_exc) { js_exc = 0; }
            if (r.t == JV_STR) return r;
        }
        return v_str("[object Object]");
    }
    return v_str("");
}

static unsigned long long str_hash(const char *s)
{
    unsigned long long h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

/* forward decls */
static JsVal get_prop(JsVal obj, const char *name);
static void set_prop(JsVal obj, const char *name, JsVal val);
static JsVal get_index(JsVal obj, i64 idx);
static void set_index(JsVal obj, i64 idx, JsVal val);
static JsVal get_member(JsVal obj, JsVal key);
static void set_member(JsVal obj, JsVal key, JsVal val);
static JsVal call_value(JsVal fn, JsVal thisv, JsVal *args, int argc);
static JsVal construct_value(JsVal fn, JsVal *args, int argc);
static void js_throw_error(const char *name, const char *msg);
static void throw_val(JsVal v);
static JsVal eval(Node *n, JsEnv *env);
static void eval_list(Node *head, JsEnv *env);
static void js_drain_microtasks(void);

static JsVal eval(Node *n, JsEnv *env);
static JsVal eval_expr(Node *n, JsEnv *env);
static void eval_stmt(Node *n, JsEnv *env);
static void collect_var_pattern(Node *pat, JsEnv *env);
static void hoist_let_pattern(Node *pat, JsEnv *env);
static void hoist_let_pattern_loop(Node *v, JsEnv *e);

static void js_fail_set(const char *name, const char *msg)
{
    char buf[120];
    int n = 0;
    if (name) for (int i = 0; name[i] && n < 40; i++) buf[n++] = name[i];
    if (msg) { if (n < 60) buf[n++] = ':'; if (n < 100) buf[n++] = ' ';
        for (int i = 0; msg[i] && n < 118; i++) buf[n++] = msg[i]; }
    buf[n] = 0;
    js_fail(buf);
}

static void js_throw_error(const char *name, const char *msg)
{
    JsObj *o = mk_obj(KJ_ERROR);
    if (o) {
        raw_set(o, "name", v_str(name ? name : "Error"));
        raw_set(o, "message", v_str(msg ? msg : ""));
        throw_val(v_obj(o));
    }
}

static void throw_val(JsVal v)
{
    if (!js_exc) {
        js_exc = 1;
        js_exc_val = v;
    }
}

/* ---- arrays --------------------------------------------------------------- */
static int arr_reserve(JsObj *o, int need)
{
    if (need <= o->arr_cap) return 1;
    int cap = o->arr_cap ? o->arr_cap * 2 : 8;
    while (cap < need) cap *= 2;
    if (cap > 1000000) { js_throw_error("RangeError", "array too large"); return 0; }
    JsVal *na = (JsVal *)js_alloc((u32)(sizeof(JsVal) * (u32)cap));
    if (!na) return 0;
    for (int i = 0; i < o->arr_cap; i++) na[i] = o->arr[i];
    for (int i = o->arr_cap; i < cap; i++) na[i] = v_undef();
    o->arr = na;
    o->arr_cap = cap;
    return 1;
}

static void array_push_val(JsObj *o, JsVal v)
{
    if (!o || o->kind != KJ_ARRAY) return;
    if (!arr_reserve(o, o->arr_len + 1)) return;
    o->arr[o->arr_len++] = v;
}

static JsVal make_array(void)
{
    JsObj *a = mk_obj(KJ_ARRAY);
    return a ? v_obj(a) : v_null();
}

static JsVal make_array_vals(JsVal *vals, int n)
{
    JsVal a = make_array();
    if (a.t != JV_OBJ) return a;
    for (int i = 0; i < n; i++) array_push_val(a.u.o, vals[i]);
    return a;
}

static JsVal get_index(JsVal obj, i64 idx)
{
    if (idx < 0) return v_undef();
    if (obj.t == JV_STR) {
        if (obj.u.s && idx < obj.u.s->len)
            return v_str_len(obj.u.s->s + idx, 1);
        return v_undef();
    }
    if (obj.t != JV_OBJ || !obj.u.o) return v_undef();
    JsObj *o = obj.u.o;
    if (o->kind == KJ_ARRAY) {
        if (idx < o->arr_len && o->arr) return o->arr[idx];
        char key[24]; i64_text(idx, key);
        JsProp *p = find_prop(o, key);
        return p ? p->val : v_undef();
    }
    char key[24]; i64_text(idx, key);
    JsVal r = get_prop(obj, key);
    return r;
}

static void set_index(JsVal obj, i64 idx, JsVal val)
{
    if (idx < 0 || obj.t != JV_OBJ || !obj.u.o) return;
    JsObj *o = obj.u.o;
    if (o->kind == KJ_ARRAY) {
        if (!arr_reserve(o, (int)idx + 1)) return;
        for (int i = o->arr_len; i <= idx; i++) o->arr[i] = v_undef();
        o->arr[idx] = val;
        if (idx >= o->arr_len) o->arr_len = (int)idx + 1;
        return;
    }
    char key[24]; i64_text(idx, key);
    set_prop(obj, key, val);
}

static int key_numeric(JsVal key, i64 *out)
{
    if (key.t == JV_NUM) { *out = key.u.n; return *out >= 0; }
    if (key.t == JV_STR && key.u.s && key.u.s->len > 0) {
        const char *s = key.u.s->s;
        i64 v = 0;
        for (int i = 0; i < key.u.s->len; i++) {
            if (s[i] < '0' || s[i] > '9') return 0;
            v = v * 10 + (s[i] - '0');
        }
        *out = v;
        return 1;
    }
    return 0;
}

static JsVal get_member(JsVal obj, JsVal key)
{
    i64 idx;
    if ((obj.t == JV_OBJ && obj.u.o && obj.u.o->kind == KJ_ARRAY) ||
        obj.t == JV_STR) {
        if (key_numeric(key, &idx)) return get_index(obj, idx);
    }
    JsVal ks = to_strv(key);
    if (ks.t != JV_STR || !ks.u.s) return v_undef();
    return get_prop(obj, ks.u.s->s);
}

static void set_member(JsVal obj, JsVal key, JsVal val)
{
    i64 idx;
    if ((obj.t == JV_OBJ && obj.u.o && obj.u.o->kind == KJ_ARRAY) ||
        obj.t == JV_STR) {
        if (key_numeric(key, &idx)) { set_index(obj, idx, val); return; }
    }
    JsVal ks = to_strv(key);
    if (ks.t == JV_STR && ks.u.s) set_prop(obj, ks.u.s->s, val);
}

/* ---- property objects ----------------------------------------------------- */
static JsVal proto_lookup(JsObj *o, const char *name)
{
    for (JsObj *p = o ? o->proto : 0; p; p = p->proto) {
        JsProp *pr = find_prop(p, name);
        if (pr) return pr->val;
    }
    return v_undef();
}

static JsVal box_proto(JsVal obj)
{
    if (obj.t == JV_STR) {
        JsObj *b = mk_obj(KJ_PLAIN);
        if (!b) return v_undef();
        b->proto = proto_string;
        b->prim = obj;
        return v_obj(b);
    }
    if (obj.t == JV_NUM) {
        JsObj *b = mk_obj(KJ_PLAIN);
        if (!b) return v_undef();
        b->proto = proto_number; b->prim = obj; return v_obj(b);
    }
    if (obj.t == JV_BOOL) {
        JsObj *b = mk_obj(KJ_PLAIN);
        if (!b) return v_undef();
        b->proto = proto_boolean; b->prim = obj; return v_obj(b);
    }
    return v_undef();
}

static JsVal get_prop(JsVal obj, const char *name)
{
    if (!name) return v_undef();
    if (obj.t == JV_UNDEF || obj.t == JV_NULL) {
        js_throw_error("TypeError", "cannot read property of null or undefined");
        return v_undef();
    }
    if (obj.t == JV_STR) {
        if (strcmp(name, "length") == 0)
            return v_num(obj.u.s ? obj.u.s->len : 0);
        i64 idx;
        if (key_numeric(v_str(name), &idx)) return get_index(obj, idx);
        JsVal r = proto_lookup((JsObj *)0, name);
        (void)r;
        if (proto_string) {
            JsProp *p = find_prop(proto_string, name);
            if (p) return p->val;
        }
        return v_undef();
    }
    if (obj.t != JV_OBJ || !obj.u.o) return v_undef();
    JsObj *o = obj.u.o;

    if (o->kind == KJ_ARRAY) {
        if (strcmp(name, "length") == 0) return v_num(o->arr_len);
        i64 idx;
        if (key_numeric(v_str(name), &idx)) {
            if (idx < o->arr_len && o->arr) return o->arr[idx];
        }
    }
    if (o->kind == KJ_ELEMENT) {
        int handled = 0;
        JsVal r = dom_elem_get(o, name, &handled);
        if (handled) return r;
        JsProp *p = find_prop(o, name);
        if (p) return p->val;
        JsVal q = proto_lookup(o, name);
        if (q.t != JV_UNDEF) return q;
        return v_undef();
    }
    if (o->kind == KJ_STYLE) {
        JsVal r = dom_style_get_prop(o, name);
        if (r.t != JV_UNDEF) return r;
        JsVal q = proto_lookup(o, name);
        if (q.t != JV_UNDEF) return q;
        return v_str("");
    }
    if (o->kind == KJ_CLASSLIST) return dom_classlist_get(o, name);
    if (o->kind == KJ_DATASET) return dom_dataset_get(o, name);
    if (o->kind == KJ_DOC) {
        int handled = 0;
        JsVal r = dom_doc_get(name, &handled);
        if (handled) return r;
        JsProp *p = find_prop(o, name);
        if (p) return p->val;
        JsVal q = proto_lookup(o, name);
        if (q.t != JV_UNDEF) return q;
        return v_undef();
    }
    if (o->kind == KJ_WINDOW) {
        int handled = 0;
        JsVal r = dom_window_get(name, &handled);
        if (handled) return r;
        JsProp *p = find_prop(o, name);
        if (p) return p->val;
        if (globals) {
            JsVal gv = env_get(globals, name);
            if (gv.t != JV_UNDEF) return gv;
        }
        JsVal q = proto_lookup(o, name);
        if (q.t != JV_UNDEF) return q;
        return v_undef();
    }
    JsProp *p = find_prop(o, name);
    if (p) return p->val;
    JsVal q = proto_lookup(o, name);
    if (q.t != JV_UNDEF) return q;
    if (o->kind == KJ_PLAIN && o->prim.t == JV_STR) {
        if (proto_string) {
            JsProp *sp = find_prop(proto_string, name);
            if (sp) return sp->val;
        }
    }
    if (o->kind == KJ_PLAIN && o->prim.t == JV_NUM && proto_number) {
        JsProp *sp = find_prop(proto_number, name);
        if (sp) return sp->val;
    }
    if (o->kind == KJ_PLAIN && o->prim.t == JV_BOOL && proto_boolean) {
        JsProp *sp = find_prop(proto_boolean, name);
        if (sp) return sp->val;
    }
    return v_undef();
}

static void set_prop(JsVal obj, const char *name, JsVal val)
{
    if (obj.t != JV_OBJ || !obj.u.o || !name) return;
    JsObj *o = obj.u.o;
    if (o->kind == KJ_ELEMENT) {
        if (dom_elem_set(o, name, val)) return;
        raw_set(o, name, val);
        return;
    }
    if (o->kind == KJ_STYLE) { dom_style_set_prop(o, name, val); return; }
    if (o->kind == KJ_DATASET) { dom_dataset_set(o, name, val); return; }
    if (o->kind == KJ_DOC) {
        dom_doc_set(name, val);
        if (strcmp(name, "title") == 0) return;
        raw_set(o, name, val);
        return;
    }
    if (o->kind == KJ_WINDOW) { dom_window_set(name, val); return; }
    if (o->kind == KJ_ARRAY && strcmp(name, "length") == 0) {
        int n = (int)to_num(val);
        if (n < 0) n = 0;
        if (arr_reserve(o, n)) {
            for (int i = o->arr_len; i < n; i++) o->arr[i] = v_undef();
            o->arr_len = n;
        }
        return;
    }
    raw_set(o, name, val);
}

/* ---- value ops ------------------------------------------------------------ */
static int value_eq(JsVal a, JsVal b, int strict)
{
    if (a.t != b.t) {
        if (strict) return 0;
        if ((a.t == JV_NULL && b.t == JV_UNDEF) || (a.t == JV_UNDEF && b.t == JV_NULL))
            return 1;
        if (a.t == JV_BOOL || b.t == JV_BOOL || a.t == JV_NUM || b.t == JV_NUM)
            return to_num(a) == to_num(b);
        return 0;
    }
    switch (a.t) {
    case JV_UNDEF: case JV_NULL: return 1;
    case JV_BOOL: return a.u.b == b.u.b;
    case JV_NUM: return a.u.n == b.u.n;
    case JV_STR:
        if (!a.u.s || !b.u.s) return a.u.s == b.u.s;
        return a.u.s->len == b.u.s->len &&
               memcmp(a.u.s->s, b.u.s->s, (size_t)a.u.s->len) == 0;
    default: return a.u.o == b.u.o;
    }
}

static JsVal concat_str(JsVal a, JsVal b)
{
    JsVal sa = to_strv(a), sb = to_strv(b);
    int la = (sa.t == JV_STR && sa.u.s) ? sa.u.s->len : 0;
    int lb = (sb.t == JV_STR && sb.u.s) ? sb.u.s->len : 0;
    char *buf = (char *)js_alloc((u32)(la + lb + 1));
    if (!buf) return v_str("");
    if (la) memcpy(buf, sa.u.s->s, (size_t)la);
    if (lb) memcpy(buf + la, sb.u.s->s, (size_t)lb);
    buf[la + lb] = 0;
    JsStr *r = make_jstr(buf, la + lb);
    JsVal v; v.t = JV_STR; v.u.s = r; return v;
}

static i64 to_int32(i64 v) { return (i64)(int)v; }

static i64 js_pow(i64 a, i64 b)
{
    if (b < 0) return 0;
    i64 r = 1;
    while (b) { if (b & 1) r *= a; a *= a; b >>= 1; }
    return r;
}

static JsVal eval_bin(int op, JsVal a, JsVal b)
{
    switch (op) {
    case OP_ADD:
        if (a.t == JV_STR || b.t == JV_STR) return concat_str(a, b);
        return v_num(to_num(a) + to_num(b));
    case OP_SUB: return v_num(to_num(a) - to_num(b));
    case OP_MUL: return v_num(to_num(a) * to_num(b));
    case OP_DIV: { i64 d = to_num(b); if (!d) { js_throw_error("RangeError", "division by zero"); return v_undef(); } return v_num(to_num(a) / d); }
    case OP_MOD: { i64 d = to_num(b); if (!d) return v_num(0); return v_num(to_num(a) % d); }
    case OP_POW: return v_num(js_pow(to_num(a), to_num(b)));
    case OP_EQ: return v_bool(value_eq(a, b, 0));
    case OP_NE: return v_bool(!value_eq(a, b, 0));
    case OP_SEQ: return v_bool(value_eq(a, b, 1));
    case OP_SNE: return v_bool(!value_eq(a, b, 1));
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
        int r;
        if (a.t == JV_STR && b.t == JV_STR && a.u.s && b.u.s) r = strcmp(a.u.s->s, b.u.s->s);
        else { i64 x = to_num(a), y = to_num(b); r = x < y ? -1 : (x > y ? 1 : 0); }
        if (op == OP_LT) return v_bool(r < 0);
        if (op == OP_LE) return v_bool(r <= 0);
        if (op == OP_GT) return v_bool(r > 0);
        return v_bool(r >= 0);
    }
    case OP_BAND: return v_num(to_int32(to_num(a)) & to_int32(to_num(b)));
    case OP_BOR: return v_num(to_int32(to_num(a)) | to_int32(to_num(b)));
    case OP_BXOR: return v_num(to_int32(to_num(a)) ^ to_int32(to_num(b)));
    case OP_SHL: return v_num(to_int32(to_num(a)) << (to_num(b) & 31));
    case OP_SHR: return v_num(to_int32(to_num(a)) >> (to_num(b) & 31));
    case OP_USHR: return v_num((i64)((u32)to_int32(to_num(a)) >> (to_num(b) & 31)));
    case OP_IN: {
        if (b.t != JV_OBJ || !b.u.o) return v_bool(0);
        JsVal ks = to_strv(a);
        if (ks.t != JV_STR || !ks.u.s) return v_bool(0);
        if (b.u.o->kind == KJ_ARRAY) {
            i64 idx;
            if (key_numeric(ks, &idx)) return v_bool(idx >= 0 && idx < b.u.o->arr_len);
        }
        return v_bool(find_prop(b.u.o, ks.u.s->s) != 0);
    }
    case OP_INSTANCEOF: {
        if (b.t != JV_OBJ || !b.u.o || a.t != JV_OBJ || !a.u.o) return v_bool(0);
        JsVal pr = get_prop(b, "prototype");
        if (pr.t != JV_OBJ || !pr.u.o) return v_bool(0);
        for (JsObj *p = a.u.o->proto; p; p = p->proto)
            if (p == pr.u.o) return v_bool(1);
        return v_bool(0);
    }
    default: return v_undef();
    }
}

static const char *type_name(JsVal v)
{
    switch (v.t) {
    case JV_UNDEF: return "undefined";
    case JV_NULL: return "object";
    case JV_BOOL: return "boolean";
    case JV_NUM: return "number";
    case JV_STR: return "string";
    default:
        if (v.u.o && (v.u.o->kind == KJ_FUNC || v.u.o->kind == KJ_NATIVE ||
                      v.u.o->kind == KJ_NATIVE2)) return "function";
        return "object";
    }
}

/* ---- exceptions and flow -------------------------------------------------- */
static void clear_exc(void) { js_exc = 0; js_exc_val = v_undef(); }

static int flow_break(void) { return js_flow != 0; }

/* ---- function calls ------------------------------------------------------- */
static JsVal bind_param(Node *p, JsVal v, JsEnv *e, JsVal *args, int argc, int idx, int *next_idx, int mode);

static void assign_lvalue(Node *t, JsEnv *env, JsVal val);

static void bind_ident(Node *pat, JsVal v, JsEnv *e, int mode)
{
    if (!pat || pat->type != N_IDENT) return;
    if (mode == 0) env_define(e, pat->str, v);
    else if (mode == 1) env_set(e, pat->str, v);
    else {
        if (env_lookup(e, pat->str)) env_set(e, pat->str, v);
        else {
            if (globals) {
                set_prop(dom_win_obj ? v_obj(dom_win_obj) : v_undef(), pat->str, v);
                env_set(e, pat->str, v);
            }
        }
    }
}

static void bind_pattern(Node *pat, JsVal v, JsEnv *e, int mode)
{
    if (!pat || js_exc) return;
    if (pat->type == N_IDENT) { bind_ident(pat, v, e, mode); return; }
    if (pat->type == N_PAT_DEFAULT) {
        if (v.t == JV_UNDEF) { v = eval(pat->b, e); if (js_exc) return; }
        bind_pattern(pat->a, v, e, mode);
        return;
    }
    if (pat->type == N_PAT_REST) { bind_pattern(pat->a, v, e, mode); return; }
    if (pat->type == N_PAT_ARRAY) {
        int i = 0;
        for (Node *el = pat->a; el && !js_exc; el = el->next, i++) {
            if (el->type == N_UNDEF) continue;
            if (el->type == N_PAT_REST) {
                JsVal rest = make_array();
                if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_ARRAY) {
                    for (int k = i; k < v.u.o->arr_len; k++)
                        array_push_val(rest.u.o, get_index(v, k));
                }
                bind_pattern(el->a, rest, e, mode);
                break;
            }
            JsVal item = v_undef();
            if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_ARRAY) item = get_index(v, i);
            else if (v.t == JV_STR) item = get_index(v, i);
            else if (v.t == JV_OBJ && v.u.o) item = get_member(v, v_num(i));
            bind_pattern(el, item, e, mode);
        }
        return;
    }
    if (pat->type == N_PAT_OBJECT) {
        for (Node *pp = pat->a; pp && !js_exc; pp = pp->next) {
            if (pp->type != N_PROP_PAT) continue;
            JsVal key;
            if (pp->flags & 1) {
                key = eval(pp->a, e);
                if (js_exc) return;
            } else {
                key = v_str(pp->str ? pp->str : "");
            }
            JsVal pv = (v.t == JV_OBJ || v.t == JV_STR) ? get_member(v, key) : v_undef();
            if (js_exc) return;
            bind_pattern(pp->b, pv, e, mode);
        }
        return;
    }
    if (pat->type == N_MEMBER || pat->type == N_INDEX) {
        assign_lvalue(pat, e, v);
        return;
    }
    if (pat->type == N_PAT_ARRAY || pat->type == N_PAT_OBJECT) return;
}

static int count_params(Node *head)
{
    int n = 0;
    for (Node *p = head; p; p = p->next) n++;
    return n;
}

static void bind_params(Node *head, JsVal *args, int argc, JsEnv *e)
{
    int idx = 0;
    for (Node *p = head; p && !js_exc; p = p->next) {
        if (p->type == N_PAT_REST) {
            JsVal rest = make_array();
            for (int k = idx; k < argc; k++) array_push_val(rest.u.o, args[k]);
            bind_pattern(p->a, rest, e, 0);
            idx = argc;
            break;
        }
        JsVal v = idx < argc ? args[idx] : v_undef();
        bind_pattern(p, v, e, 0);
        idx++;
    }
}

static JsObj *make_function(Node *f, JsEnv *env)
{
    JsObj *o = mk_obj(KJ_FUNC);
    if (!o) return 0;
    o->fnode = f;
    o->env = env;
    o->flags = f->op;
    if (f->op & JF_ARROW) {
        o->prim = js_this;
    }
    if (f->str) raw_set(o, "name", v_str(f->str));
    raw_set(o, "length", v_num(count_params(f->a)));
    return o;
}

static JsVal call_user(Node *f, JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    if (js_depth > 120) {
        js_throw_error("RangeError", "call stack is too deep");
        return v_undef();
    }
    int is_arrow = (f->op & JF_ARROW) != 0;
    int saved_flow = js_flow;
    int saved_exc = js_exc;
    JsVal saved_exc_val = js_exc_val;
    JsVal saved_ret = js_retval;
    JsVal saved_this = js_this;
    js_flow = 0;
    js_depth++;
    if (!is_arrow)
        js_this = thisv;

    JsEnv *e = env_new(self->env);
    e->is_func = 1;
    if (!is_arrow && f->str)
        env_define(e, f->str, v_obj(self));
    bind_params(f->a, args, argc, e);
    /* arguments array-like */
    if (!is_arrow) {
        JsObj *ar = mk_obj(KJ_PLAIN);
        if (ar) {
            for (int i = 0; i < argc; i++) {
                char kb[16]; i64_text(i, kb);
                raw_set(ar, kb, args[i]);
            }
            raw_set(ar, "length", v_num(argc));
            env_define(e, "arguments", v_obj(ar));
        }
    }

    JsVal result = v_undef();
    if (f->b) {
        if (f->b->type == N_BLOCK) {
            eval_stmt(f->b, e);
        } else {
            result = eval_expr(f->b, e);
            if (js_exc) {
                /* propagate */
            }
        }
        if (!js_exc && js_flow == 3) { result = js_retval; js_flow = 0; js_retval = v_undef(); }
    }
    int local_exc = js_exc;
    JsVal local_exc_val = js_exc_val;
    js_exc = saved_exc;
    js_exc_val = saved_exc_val;
    js_flow = saved_flow;
    js_retval = saved_ret;
    js_this = saved_this;
    js_depth--;

    if (f->op & JF_ASYNC) {
        JsObj *pr = mk_obj(KJ_PROMISE);
        if (!pr) return v_undef();
        if (local_exc) { pr->state = 2; pr->prim = local_exc_val; }
        else { pr->state = 1; pr->prim = result; }
        return v_obj(pr);
    }
    if (local_exc) {
        throw_val(local_exc_val);
        return v_undef();
    }
    return result;
}

static JsVal call_value(JsVal fn, JsVal thisv, JsVal *args, int argc)
{
    if (js_exc) return v_undef();
    if (fn.t != JV_OBJ || !fn.u.o) {
        js_throw_error("TypeError", "value is not a function");
        return v_undef();
    }
    JsObj *o = fn.u.o;
    if (o->kind == KJ_NATIVE) {
        if (!o->native) return v_undef();
        return o->native(thisv, args, argc);
    }
    if (o->kind == KJ_NATIVE2) {
        if (!o->native2) return v_undef();
        return o->native2(o, thisv, args, argc);
    }
    if (o->kind == KJ_FUNC && o->fnode) {
        JsVal tv = thisv;
        if (o->flags & JF_ARROW) tv = o->prim;
        return call_user(o->fnode, o, tv, args, argc);
    }
    js_throw_error("TypeError", "value is not a function");
    return v_undef();
}

static JsVal construct_value(JsVal fn, JsVal *args, int argc)
{
    if (fn.t != JV_OBJ || !fn.u.o) {
        js_throw_error("TypeError", "not a constructor");
        return v_undef();
    }
    JsObj *o = fn.u.o;
    if (o->kind == KJ_NATIVE || o->kind == KJ_NATIVE2) {
        JsVal tv = v_undef();
        JsVal r = call_value(fn, tv, args, argc);
        return r;
    }
    if (o->kind == KJ_FUNC && o->fnode) {
        JsObj *no = mk_obj(KJ_PLAIN);
        if (!no) return v_undef();
        JsVal pv = get_prop(fn, "prototype");
        if (pv.t == JV_OBJ && pv.u.o) no->proto = pv.u.o;
        JsVal r = call_user(o->fnode, o, v_obj(no), args, argc);
        if (r.t == JV_OBJ && r.u.o && r.u.o) return r;
        return v_obj(no);
    }
    js_throw_error("TypeError", "not a constructor");
    return v_undef();
}

/* ---- lvalues -------------------------------------------------------------- */
typedef struct {
    int kind; /* 0 ident, 1 member, 2 index */
    Node *node;
    JsEnv *env;
    JsVal obj;
} LRef;

static int eval_ref(Node *t, JsEnv *env, LRef *r)
{
    r->kind = 0; r->node = t; r->env = env; r->obj = v_undef();
    if (!t) return 0;
    if (t->type == N_IDENT) { r->kind = 0; return 1; }
    if (t->type == N_MEMBER) {
        r->obj = eval(t->a, env);
        if (js_exc) return 0;
        r->kind = 1; return 1;
    }
    if (t->type == N_INDEX) {
        r->obj = eval(t->a, env);
        if (js_exc) return 0;
        r->kind = 2; return 1;
    }
    return 0;
}

static JsVal ref_get(LRef *r, JsVal *keyout)
{
    if (r->kind == 0) return env_get(r->env, r->node->str);
    if (r->kind == 1) return get_prop(r->obj, r->node->str);
    JsVal k = eval(r->node->b, r->env);
    if (keyout) *keyout = k;
    if (js_exc) return v_undef();
    return get_member(r->obj, k);
}

static void ref_set(LRef *r, JsVal key, JsVal val)
{
    if (r->kind == 0) {
        if (r->env == globals || !env_lookup(r->env, r->node->str)) {
            if (r->env == globals) {
                env_set(r->env, r->node->str, val);
                if (dom_win_obj) raw_set(dom_win_obj, r->node->str, val);
                return;
            }
        }
        env_set(r->env, r->node->str, val);
        return;
    }
    if (r->kind == 1) { set_prop(r->obj, r->node->str, val); return; }
    set_member(r->obj, key, val);
}

static void assign_lvalue(Node *t, JsEnv *env, JsVal val)
{
    if (!t || js_exc) return;
    if (t->type == N_IDENT) { env_set(env, t->str, val); return; }
    if (t->type == N_MEMBER) {
        JsVal o = eval(t->a, env);
        if (!js_exc) set_prop(o, t->str, val);
        return;
    }
    if (t->type == N_INDEX) {
        JsVal o = eval(t->a, env);
        JsVal k = eval(t->b, env);
        if (!js_exc) set_member(o, k, val);
        return;
    }
    if (t->type == N_ARRAY || t->type == N_PAT_ARRAY || t->type == N_OBJECT ||
        t->type == N_PAT_OBJECT) {
        Node *p = t;
        if (t->type == N_ARRAY || t->type == N_OBJECT) p = expr_to_pattern(t);
        bind_pattern(p, val, env, 2);
        return;
    }
    if (t->type == N_PAT_DEFAULT) {
        bind_pattern(t, val, env, 2);
        return;
    }
    js_throw_error("ReferenceError", "invalid assignment target");
}

/* ---- expression evaluation ------------------------------------------------ */
static int compound_bin(int op)
{
    switch (op) {
    case OP_ADD_A: return OP_ADD;
    case OP_SUB_A: return OP_SUB;
    case OP_MUL_A: return OP_MUL;
    case OP_DIV_A: return OP_DIV;
    case OP_MOD_A: return OP_MOD;
    case OP_POW_A: return OP_POW;
    case OP_SHL_A: return OP_SHL;
    case OP_SHR_A: return OP_SHR;
    case OP_USHR_A: return OP_USHR;
    case OP_BAND_A: return OP_BAND;
    case OP_BOR_A: return OP_BOR;
    case OP_BXOR_A: return OP_BXOR;
    case OP_AND_A: return OP_AND;
    case OP_OR_A: return OP_OR;
    case OP_NULLISH_A: return OP_NULLISH;
    default: return -1;
    }
}

static Node *g_call_args; /* not used */

static JsVal call_node(Node *call, JsEnv *env, JsVal *this_override, int has_override)
{
    JsVal fn, thisv = v_undef();
    Node *callee = call->a;
    if (!has_override && callee && (callee->type == N_MEMBER || callee->type == N_INDEX)) {
        if (callee->type == N_MEMBER) {
            thisv = eval(callee->a, env);
            if (js_exc) return v_undef();
            fn = get_prop(thisv, callee->str);
        } else {
            thisv = eval(callee->a, env);
            if (js_exc) return v_undef();
            JsVal k = eval(callee->b, env);
            if (js_exc) return v_undef();
            fn = get_member(thisv, k);
        }
    } else {
        if (has_override) thisv = *this_override;
        fn = eval(callee, env);
    }
    if (js_exc) return v_undef();
    /* spread + evaluate args */
    JsVal *av = 0;
    int ac = 0, cap = 0;
    int total = 0;
    for (Node *a = call->b; a; a = a->next) total++;
    if (total > 0) {
        cap = total + 8;
        av = (JsVal *)js_alloc((u32)(sizeof(JsVal) * (u32)cap));
        if (!av) return v_undef();
    }
    for (Node *a = call->b; a && !js_exc; a = a->next) {
        if (a->type == N_SPREAD) {
            JsVal sv = eval(a->a, env);
            if (js_exc) break;
            if (sv.t == JV_OBJ && sv.u.o && sv.u.o->kind == KJ_ARRAY) {
                for (int i = 0; i < sv.u.o->arr_len; i++) {
                    if (ac >= cap) {
                        int nc = cap * 2 + 4;
                        JsVal *nv = (JsVal *)js_alloc((u32)(sizeof(JsVal) * (u32)nc));
                        if (!nv) break;
                        for (int k = 0; k < ac; k++) nv[k] = av[k];
                        av = nv; cap = nc;
                    }
                    av[ac++] = get_index(sv, i);
                }
            } else if (sv.t == JV_STR && sv.u.s) {
                for (int i = 0; i < sv.u.s->len; i++) {
                    if (ac >= cap) break;
                    av[ac++] = v_str_len(sv.u.s->s + i, 1);
                }
            }
        } else {
            JsVal v = eval(a, env);
            if (js_exc) break;
            if (ac >= cap) {
                int nc = cap * 2 + 4;
                JsVal *nv = (JsVal *)js_alloc((u32)(sizeof(JsVal) * (u32)nc));
                if (!nv) break;
                for (int k = 0; k < ac; k++) nv[k] = av[k];
                av = nv; cap = nc;
            }
            av[ac++] = v;
        }
    }
    if (js_exc) return v_undef();
    return call_value(fn, thisv, av, ac);
}

static JsVal eval_chain(Node *ch, JsEnv *env, JsVal *out_this, int *have_this)
{
    JsVal cur = eval(ch->a, env);
    if (js_exc) return v_undef();
    JsVal recv = v_undef();
    int shorted = 0;
    for (Node *op = ch->b; op && !js_exc; op = op->next) {
        if (shorted) return v_undef();
        if (op->op == 1) {
            if ((op->flags & 1) && (cur.t == JV_NULL || cur.t == JV_UNDEF)) { shorted = 1; continue; }
            recv = cur;
            cur = get_prop(cur, op->str);
        } else if (op->op == 2) {
            if ((op->flags & 1) && (cur.t == JV_NULL || cur.t == JV_UNDEF)) { shorted = 1; continue; }
            JsVal k = eval(op->b, env);
            if (js_exc) return v_undef();
            recv = cur;
            cur = get_member(cur, k);
        } else {
            if ((op->flags & 1) && (cur.t == JV_NULL || cur.t == JV_UNDEF)) { shorted = 1; continue; }
            JsVal fn = cur;
            JsVal tv = recv;
            JsVal *av = 0;
            int ac = 0, cap = 0;
            for (Node *a = op->a; a && !js_exc; a = a->next) {
                if (a->type == N_SPREAD) {
                    JsVal sv = eval(a->a, env);
                    if (sv.t == JV_OBJ && sv.u.o && sv.u.o->kind == KJ_ARRAY)
                        for (int i = 0; i < sv.u.o->arr_len; i++) {
                            if (ac >= cap) { int nc = cap * 2 + 8; JsVal *nv = (JsVal*)js_alloc((u32)(sizeof(JsVal)*(u32)nc)); for (int k=0;k<ac;k++) nv[k]=av[k]; av=nv; cap=nc; }
                            av[ac++] = get_index(sv, i);
                        }
                } else {
                    JsVal v = eval(a, env);
                    if (js_exc) break;
                    if (ac >= cap) { int nc = cap * 2 + 8; JsVal *nv = (JsVal*)js_alloc((u32)(sizeof(JsVal)*(u32)nc)); for (int k=0;k<ac;k++) nv[k]=av[k]; av=nv; cap=nc; }
                    av[ac++] = v;
                }
            }
            if (js_exc) return v_undef();
            cur = call_value(fn, tv, av, ac);
            recv = v_undef();
        }
    }
    if (out_this) { *out_this = recv; *have_this = 1; }
    return cur;
}

static JsVal eval_template(Node *n, JsEnv *env)
{
    char *buf = 0;
    int cap = 0, len = 0;
    for (Node *p = n->a; p && !js_exc; p = p->next) {
        JsVal s;
        if (p->type == N_STR) s = p->str ? v_str(p->str) : v_str("");
        else s = to_strv(eval(p, env));
        if (p->type == N_STR && p->str) {
            /* strings stored are NUL terminated */
        }
        if (s.t != JV_STR || !s.u.s) continue;
        int sl = s.u.s->len;
        if (len + sl + 1 > cap) {
            int nc = (len + sl + 1) * 2 + 64;
            char *nb = (char *)js_alloc((u32)nc);
            if (!nb) break;
            for (int i = 0; i < len; i++) nb[i] = buf[i];
            buf = nb; cap = nc;
        }
        for (int i = 0; i < sl; i++) buf[len++] = s.u.s->s[i];
    }
    if (!buf) return v_str("");
    buf[len] = 0;
    JsStr *r = make_jstr(buf, len);
    JsVal v; v.t = JV_STR; v.u.s = r; return v;
}

static JsVal eval(Node *n, JsEnv *env)
{
    if (!n || js_exc) return v_undef();
    if (++js_ops > 1000000u) { js_fail("loop does not end"); return v_undef(); }
    switch (n->type) {
    case N_NUM: return v_num(n->num);
    case N_STR: return v_str(n->str ? n->str : "");
    case N_TRUE: return v_bool(1);
    case N_FALSE: return v_bool(0);
    case N_NULL: return v_null();
    case N_UNDEF: return v_undef();
    case N_THIS: return js_this;
    case N_IDENT: {
        JsBinding *b = env_lookup(env, n->str);
        if (b) return b->val;
        if (dom_win_obj) {
            JsVal wv = raw_get(dom_win_obj, n->str);
            if (wv.t != JV_UNDEF) return wv;
        }
        js_throw_error("ReferenceError", n->str);
        return v_undef();
    }
    case N_REGEX: {
        JsObj *o = mk_obj(KJ_REGEXP);
        if (!o) return v_null();
        o->prim = v_str(n->str ? n->str : "");
        const char *fl = "";
        if (n->num & 1) fl = "i";
        (void)fl;
        char fb[8]; int k = 0;
        if (n->num & 2) fb[k++] = 'g';
        if (n->num & 1) fb[k++] = 'i';
        if (n->num & 4) fb[k++] = 'm';
        if (n->num & 8) fb[k++] = 's';
        if (n->num & 16) fb[k++] = 'y';
        fb[k] = 0;
        o->prim2 = v_str(fb);
        return v_obj(o);
    }
    case N_TEMPLATE: return eval_template(n, env);
    case N_FUNC: {
        JsObj *f = make_function(n, env);
        return f ? v_obj(f) : v_null();
    }
    case N_ARRAY: {
        JsVal a = make_array();
        if (a.t != JV_OBJ) return a;
        for (Node *el = n->a; el && !js_exc; el = el->next) {
            if (el->type == N_UNDEF) { array_push_val(a.u.o, v_undef()); continue; }
            if (el->type == N_SPREAD) {
                JsVal sv = eval(el->a, env);
                if (sv.t == JV_OBJ && sv.u.o && sv.u.o->kind == KJ_ARRAY)
                    for (int i = 0; i < sv.u.o->arr_len; i++) array_push_val(a.u.o, get_index(sv, i));
                else if (sv.t == JV_STR && sv.u.s)
                    for (int i = 0; i < sv.u.s->len; i++) array_push_val(a.u.o, v_str_len(sv.u.s->s + i, 1));
                continue;
            }
            JsVal v = eval(el, env);
            if (!js_exc) array_push_val(a.u.o, v);
        }
        return a;
    }
    case N_OBJECT: {
        JsObj *o = mk_obj(KJ_PLAIN);
        if (!o) return v_null();
        for (Node *pr = n->a; pr && !js_exc; pr = pr->next) {
            if (pr->type == N_SPREAD) {
                JsVal sv = eval(pr->a, env);
                if (sv.t == JV_OBJ && sv.u.o) {
                    for (JsProp *pp = sv.u.o->props; pp; pp = pp->next)
                        if (!(pp->flags & 2)) raw_set(o, pp->name, pp->val);
                    if (sv.u.o->kind == KJ_ARRAY)
                        for (int i = 0; i < sv.u.o->arr_len; i++) {
                            char kb[24]; i64_text(i, kb);
                            raw_set(o, kb, get_index(sv, i));
                        }
                }
                continue;
            }
            if (pr->type != N_PROP) continue;
            JsVal key; const char *ks = 0; char kbuf[128];
            if (pr->flags & 1) {
                key = eval(pr->a, env);
                if (js_exc) break;
                JsVal kstr = to_strv(key);
                if (kstr.t == JV_STR && kstr.u.s) {
                    int kl = kstr.u.s->len < 127 ? kstr.u.s->len : 127;
                    for (int i = 0; i < kl; i++) kbuf[i] = kstr.u.s->s[i];
                    kbuf[kl] = 0; ks = kbuf;
                }
            } else ks = pr->str ? pr->str : "";
            JsVal val = eval(pr->b, env);
            if (js_exc) break;
            if (ks) raw_set(o, ks, val);
        }
        return v_obj(o);
    }
    case N_MEMBER: {
        JsVal o = eval(n->a, env);
        if (js_exc) return v_undef();
        return get_prop(o, n->str);
    }
    case N_INDEX: {
        JsVal o = eval(n->a, env);
        if (js_exc) return v_undef();
        JsVal k = eval(n->b, env);
        if (js_exc) return v_undef();
        return get_member(o, k);
    }
    case N_CHAIN:
        return eval_chain(n, env, 0, 0);
    case N_CALL:
        return call_node(n, env, 0, 0);
    case N_NEW: {
        JsVal fn = eval(n->a, env);
        if (js_exc) return v_undef();
        int total = 0;
        for (Node *a = n->b; a; a = a->next) total++;
        JsVal *av = total ? (JsVal *)js_alloc((u32)(sizeof(JsVal) * (u32)(total + 8))) : 0;
        int ac = 0;
        for (Node *a = n->b; a && !js_exc; a = a->next) {
            if (a->type == N_SPREAD) {
                JsVal sv = eval(a->a, env);
                if (sv.t == JV_OBJ && sv.u.o && sv.u.o->kind == KJ_ARRAY)
                    for (int i = 0; i < sv.u.o->arr_len; i++) av[ac++] = get_index(sv, i);
            } else {
                JsVal v = eval(a, env);
                if (!js_exc) av[ac++] = v;
            }
        }
        if (js_exc) return v_undef();
        return construct_value(fn, av, ac);
    }
    case N_ASSIGN: {
        int op = n->op;
        if (op == OP_ASSIGN) {
            if (n->a->type == N_ARRAY || n->a->type == N_OBJECT ||
                n->a->type == N_PAT_ARRAY || n->a->type == N_PAT_OBJECT) {
                JsVal v = eval(n->b, env);
                if (js_exc) return v_undef();
                assign_lvalue(n->a, env, v);
                return v;
            }
            LRef r; int ok = eval_ref(n->a, env, &r);
            JsVal v = eval(n->b, env);
            if (js_exc) return v_undef();
            if (ok) ref_set(&r, v_undef(), v);
            return v;
        }
        if (op == OP_AND_A || op == OP_OR_A || op == OP_NULLISH_A) {
            LRef r; int ok = eval_ref(n->a, env, &r);
            if (!ok) return v_undef();
            JsVal oldv = ref_get(&r, 0);
            if (js_exc) return v_undef();
            int doit = (op == OP_AND_A) ? js_truthy(oldv) :
                       (op == OP_OR_A) ? !js_truthy(oldv) :
                       (oldv.t == JV_NULL || oldv.t == JV_UNDEF);
            if (!doit) return oldv;
            JsVal v = eval(n->b, env);
            if (js_exc) return v_undef();
            ref_set(&r, v_undef(), v);
            return v;
        }
        LRef r; int ok = eval_ref(n->a, env, &r);
        if (!ok) { js_throw_error("ReferenceError", "invalid assignment target"); return v_undef(); }
        JsVal key = v_undef();
        JsVal oldv = ref_get(&r, &key);
        if (js_exc) return v_undef();
        JsVal rhs = eval(n->b, env);
        if (js_exc) return v_undef();
        int bop = compound_bin(op);
        JsVal v = eval_bin(bop, oldv, rhs);
        if (js_exc) return v_undef();
        ref_set(&r, key, v);
        return v;
    }
    case N_BIN: {
        int op = n->op;
        if (op == OP_AND) {
            JsVal a = eval(n->a, env);
            if (js_exc || !js_truthy(a)) return a;
            return eval(n->b, env);
        }
        if (op == OP_OR) {
            JsVal a = eval(n->a, env);
            if (js_exc || js_truthy(a)) return a;
            return eval(n->b, env);
        }
        if (op == OP_NULLISH) {
            JsVal a = eval(n->a, env);
            if (js_exc || (a.t != JV_NULL && a.t != JV_UNDEF)) return a;
            return eval(n->b, env);
        }
        JsVal a = eval(n->a, env);
        if (js_exc) return v_undef();
        JsVal b = eval(n->b, env);
        if (js_exc) return v_undef();
        return eval_bin(op, a, b);
    }
    case N_UN: {
        if (n->op == OP_TYPEOF) {
            if (n->a && n->a->type == N_IDENT) {
                JsBinding *b = env_lookup(env, n->a->str);
                if (!b) return v_str("undefined");
            }
            JsVal v = eval(n->a, env);
            if (js_exc) return v_undef();
            return v_str(type_name(v));
        }
        if (n->op == OP_DELETE) {
            if (n->a && n->a->type == N_MEMBER) {
                JsVal o = eval(n->a->a, env);
                if (o.t == JV_OBJ && o.u.o) {
                    JsProp *p = find_prop(o.u.o, n->a->str);
                    if (p) p->flags |= 2;
                }
                return v_bool(1);
            }
            if (n->a && n->a->type == N_INDEX) {
                JsVal o = eval(n->a->a, env);
                JsVal k = eval(n->a->b, env);
                if (o.t == JV_OBJ && o.u.o) {
                    JsVal ks = to_strv(k);
                    if (ks.t == JV_STR && ks.u.s) {
                        JsProp *p = find_prop(o.u.o, ks.u.s->s);
                        if (p) p->flags |= 2;
                    }
                }
                return v_bool(1);
            }
            return v_bool(1);
        }
        JsVal v = eval(n->a, env);
        if (js_exc) return v_undef();
        if (n->op == OP_NOT) return v_bool(!js_truthy(v));
        if (n->op == OP_SUB) return v_num(-to_num(v));
        if (n->op == OP_ADD) return v_num(to_num(v));
        if (n->op == OP_VOID) return v_undef();
        return v_undef();
    }
    case N_UPDATE: {
        LRef r; int ok = eval_ref(n->a, env, &r);
        if (!ok) return v_undef();
        JsVal key = v_undef();
        JsVal oldv = ref_get(&r, &key);
        if (js_exc) return v_undef();
        i64 nv = to_num(oldv) + (n->op == OP_INC ? 1 : -1);
        ref_set(&r, key, v_num(nv));
        return (n->flags & 1) ? v_num(nv) : v_num(to_num(oldv));
    }
    case N_COND: {
        JsVal c = eval(n->a, env);
        if (js_exc) return v_undef();
        return js_truthy(c) ? eval(n->b, env) : eval(n->c, env);
    }
    case N_SEQ:
        eval(n->a, env);
        if (js_exc) return v_undef();
        return eval(n->b, env);
    case N_AWAIT: {
        JsVal v = eval(n->a, env);
        if (js_exc) return v_undef();
        if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_PROMISE) {
            JsObj *p = v.u.o;
            if (p->state == 2) { throw_val(p->prim); return v_undef(); }
            if (p->state == 1) return p->prim;
            return v_undef();
        }
        return v;
    }
    default:
        return v_undef();
    }
}

static JsVal eval_expr(Node *n, JsEnv *env) { return eval(n, env); }

/* ---- statements ----------------------------------------------------------- */
static void hoist_decls(Node *head, JsEnv *env)
{
    for (Node *st = head; st; st = st->next) {
        Node *n = st;
        if (n->type == N_FUNC && n->str) {
            env_define(env, n->str, v_obj(make_function(n, env)));
        } else if (n->type == N_VAR && n->op == 0) {
            for (Node *d = n->a; d; d = d->next) collect_var_pattern(d->a, env);
        }
    }
}

static void collect_var_pattern(Node *pat, JsEnv *env)
{
    if (!pat) return;
    if (pat->type == N_IDENT) { env_def_var(env, pat->str, v_undef()); return; }
    if (pat->type == N_PAT_DEFAULT) { collect_var_pattern(pat->a, env); return; }
    if (pat->type == N_PAT_REST) { collect_var_pattern(pat->a, env); return; }
    if (pat->type == N_PAT_ARRAY) {
        for (Node *e = pat->a; e; e = e->next) {
            if (e->type == N_UNDEF) continue;
            collect_var_pattern(e->type == N_PAT_REST ? e->a : e, env);
        }
        return;
    }
    if (pat->type == N_PAT_OBJECT) {
        for (Node *pp = pat->a; pp; pp = pp->next) {
            if (pp->type == N_PROP_PAT) collect_var_pattern(pp->b, env);
            else if (pp->type == N_PAT_REST) collect_var_pattern(pp->a, env);
        }
    }
}

static void hoist_block_lets(Node *head, JsEnv *env)
{
    /* let/const/function declarations are created up-front in the block env */
    for (Node *st = head; st; st = st->next) {
        Node *n = st;
        if (n->type == N_VAR && n->op != 0) {
            for (Node *d = n->a; d; d = d->next) hoist_let_pattern(d->a, env);
        } else if (n->type == N_FUNC && n->str) {
            env_define(env, n->str, v_obj(make_function(n, env)));
        }
    }
}

static void hoist_let_pattern(Node *pat, JsEnv *env)
{
    if (!pat) return;
    if (pat->type == N_IDENT) { env_define(env, pat->str, v_undef()); return; }
    if (pat->type == N_PAT_DEFAULT) { hoist_let_pattern(pat->a, env); return; }
    if (pat->type == N_PAT_REST) { hoist_let_pattern(pat->a, env); return; }
    if (pat->type == N_PAT_ARRAY) {
        for (Node *e = pat->a; e; e = e->next) {
            if (e->type == N_UNDEF) continue;
            hoist_let_pattern(e->type == N_PAT_REST ? e->a : e, env);
        }
        return;
    }
    if (pat->type == N_PAT_OBJECT) {
        for (Node *pp = pat->a; pp; pp = pp->next) {
            if (pp->type == N_PROP_PAT) hoist_let_pattern(pp->b, env);
            else if (pp->type == N_PAT_REST) hoist_let_pattern(pp->a, env);
        }
    }
}

static void exec_var(Node *n, JsEnv *env)
{
    for (Node *d = n->a; d && !js_exc; d = d->next) {
        JsVal v = d->b ? eval(d->b, env) : v_undef();
        if (js_exc) break;
        if (n->op == 0) bind_pattern(d->a, v, env, 0);
        else if (n->op == 1) bind_pattern(d->a, v, env, 1);
        else bind_pattern(d->a, v, env, 1);
    }
}

static void eval_stmt(Node *n, JsEnv *env)
{
    if (!n || js_exc || js_flow) return;
    switch (n->type) {
    case N_BLOCK: {
        if (!n->a) break;
        JsEnv *e = env_new(env);
        hoist_block_lets(n->a, e);
        hoist_decls(n->a, e);
        for (Node *st = n->a; st && !js_exc && !js_flow; st = st->next)
            eval_stmt(st, e);
        break;
    }
    case N_VAR:
        exec_var(n, env);
        break;
    case N_FUNC:
        /* declarations are hoisted; expression statements handled elsewhere */
        if (n->str) {
            /* nothing: hoisted */
        } else {
            eval(n, env);
        }
        break;
    case N_EXPR:
        eval(n->a, env);
        break;
    case N_IF: {
        JsVal c = eval(n->a, env);
        if (js_exc) break;
        if (js_truthy(c)) eval_stmt(n->b, env);
        else if (n->c) eval_stmt(n->c, env);
        break;
    }
    case N_WHILE:
        while (!js_exc && !js_flow) {
            JsVal c = eval(n->a, env);
            if (js_exc || !js_truthy(c)) break;
            eval_stmt(n->b, env);
            if (js_flow == 1) { js_flow = 0; break; }
            if (js_flow == 2) { js_flow = 0; continue; }
            if (js_flow == 3) break;
        }
        break;
    case N_DO:
        while (!js_exc) {
            eval_stmt(n->b, env);
            if (js_flow == 1) { js_flow = 0; break; }
            if (js_flow == 2) { js_flow = 0; }
            else if (js_flow == 3) break;
            JsVal c = eval(n->a, env);
            if (js_exc || !js_truthy(c)) break;
        }
        break;
    case N_FOR: {
        JsEnv *e = env_new(env);
        if (n->a) {
            if (n->a->type == N_VAR) {
                hoist_let_pattern_loop(n->a, e);
                exec_var(n->a, e);
            } else eval_stmt(n->a, e);
        }
        while (!js_exc && !js_flow) {
            if (n->b) {
                JsVal c = eval(n->b, e);
                if (js_exc || !js_truthy(c)) break;
            }
            eval_stmt(n->d, e);
            if (js_flow == 1) { js_flow = 0; break; }
            if (js_flow == 2) js_flow = 0;
            else if (js_flow == 3) break;
            if (n->c) { eval(n->c, e); if (js_exc) break; }
        }
        break;
    }
    case N_FOROF: case N_FORIN: {
        int is_of = n->type == N_FOROF;
        JsVal rhs = eval(n->b, env);
        if (js_exc) break;
        JsEnv *loop_env = env_new(env);
        Node *lhs = n->a;
        int is_var = lhs && lhs->type == N_VAR;
        Node *pat = 0;
        if (is_var) {
            if (lhs->op != 0)
                for (Node *d = lhs->a; d; d = d->next) hoist_let_pattern(d->a, loop_env);
            Node *d = lhs->a;
            pat = d ? d->a : 0;
        } else pat = lhs;
        if (is_of) {
            if (rhs.t == JV_OBJ && rhs.u.o && rhs.u.o->kind == KJ_ARRAY) {
                JsObj *ao = rhs.u.o;
                for (int i = 0; i < ao->arr_len && !js_exc; i++) {
                    JsVal item = get_index(rhs, i);
                    if (is_var) bind_pattern(pat, item, loop_env, lhs->op ? 1 : 0);
                    else bind_pattern(pat, item, env, 2);
                    eval_stmt(n->c, loop_env);
                    if (js_flow == 1) { js_flow = 0; break; }
                    if (js_flow == 2) js_flow = 0;
                    else if (js_flow == 3) break;
                }
            } else if (rhs.t == JV_STR && rhs.u.s) {
                for (int i = 0; i < rhs.u.s->len && !js_exc; i++) {
                    JsVal item = v_str_len(rhs.u.s->s + i, 1);
                    if (is_var) bind_pattern(pat, item, loop_env, lhs->op ? 1 : 0);
                    else bind_pattern(pat, item, env, 2);
                    eval_stmt(n->c, loop_env);
                    if (js_flow == 1) { js_flow = 0; break; }
                    if (js_flow == 2) js_flow = 0;
                    else if (js_flow == 3) break;
                }
            } else if (rhs.t == JV_OBJ && rhs.u.o && rhs.u.o->kind == KJ_SET) {
                JsVal arr = get_prop(rhs, "__items");
                if (arr.t == JV_OBJ && arr.u.o && arr.u.o->kind == KJ_ARRAY)
                    for (int i = 0; i < arr.u.o->arr_len && !js_exc; i++) {
                        JsVal item = get_index(arr, i);
                        if (is_var) bind_pattern(pat, item, loop_env, lhs->op ? 1 : 0);
                        else bind_pattern(pat, item, env, 2);
                        eval_stmt(n->c, loop_env);
                        if (js_flow == 1) { js_flow = 0; break; }
                        if (js_flow == 2) js_flow = 0;
                        else if (js_flow == 3) break;
                    }
            }
        } else {
            if (rhs.t == JV_OBJ && rhs.u.o) {
                JsObj *ao = rhs.u.o;
                int nidx = ao->kind == KJ_ARRAY ? ao->arr_len : 0;
                for (int i = 0; i < nidx && !js_exc; i++) {
                    char kb[24]; i64_text(i, kb);
                    JsVal kv = v_str(kb);
                    if (is_var) bind_pattern(pat, kv, loop_env, lhs->op ? 1 : 0);
                    else bind_pattern(pat, kv, env, 2);
                    eval_stmt(n->c, loop_env);
                    if (js_flow == 1) { js_flow = 0; break; }
                    if (js_flow == 2) js_flow = 0;
                    else if (js_flow == 3) break;
                }
                for (JsProp *pp = ao->props; pp && !js_exc; pp = pp->next) {
                    if (pp->flags & 2) continue;
                    if (is_var) bind_pattern(pat, v_str(pp->name), loop_env, lhs->op ? 1 : 0);
                    else bind_pattern(pat, v_str(pp->name), env, 2);
                    eval_stmt(n->c, loop_env);
                    if (js_flow == 1) { js_flow = 0; break; }
                    if (js_flow == 2) js_flow = 0;
                    else if (js_flow == 3) break;
                }
            }
        }
        break;
    }
    case N_RETURN: {
        JsVal v = n->a ? eval(n->a, env) : v_undef();
        if (!js_exc) { js_retval = v; js_flow = 3; }
        break;
    }
    case N_BREAK: js_flow = 1; break;
    case N_CONTINUE: js_flow = 2; break;
    case N_THROW: {
        JsVal v = eval(n->a, env);
        if (!js_exc) throw_val(v);
        break;
    }
    case N_TRY: {
        int saved_exc = js_exc;
        JsVal saved_val = js_exc_val;
        (void)saved_exc; (void)saved_val;
        js_exc = 0;
        eval_stmt(n->a, env);
        if (js_exc && n->b) {
            JsVal ev = js_exc_val;
            js_exc = 0;
            JsEnv *ce = env_new(env);
            if (n->b->a) bind_pattern(n->b->a, ev, ce, 0);
            if (!js_exc) eval_stmt(n->b->b, ce);
        }
        if (n->c) {
            int keep_exc = js_exc;
            JsVal keep_val = js_exc_val;
            int keep_flow = js_flow;
            JsVal keep_ret = js_retval;
            js_exc = 0;
            eval_stmt(n->c, env);
            if (js_exc) {
                /* finally overrides */
            } else {
                js_exc = keep_exc;
                js_exc_val = keep_val;
                if (keep_flow) { js_flow = keep_flow; js_retval = keep_ret; }
            }
        }
        break;
    }
    case N_EMPTY:
    default:
        break;
    }
}

static void hoist_let_pattern_loop(Node *v, JsEnv *e)
{
    if (v->op != 0)
        for (Node *d = v->a; d; d = d->next) hoist_let_pattern(d->a, e);
}

/* ------------------------------------------------------------------------- */
/*  Promises and microtasks                                                  */
/* ------------------------------------------------------------------------- */
typedef struct JsReaction {
    JsVal onf, onr, value, child;
    int rej;       /* source settled rejected */
    int adopt;     /* 1 = propagate value to child promise directly */
    int unused;
    struct JsReaction *next;
} JsReaction;

typedef struct JsJob {
    int kind;      /* 1 reaction, 2 call */
    JsReaction *r;
    JsVal fn, thisv, arg;
    struct JsJob *next;
} JsJob;

static JsJob *job_head, *job_tail;
static int job_count;

static void job_push(JsJob *j)
{
    if (!j || job_count > 40000) return;
    j->next = 0;
    if (job_tail) job_tail->next = j; else job_head = j;
    job_tail = j;
    job_count++;
}

static JsVal promise_new(void)
{
    JsObj *p = mk_obj(KJ_PROMISE);
    return p ? v_obj(p) : v_null();
}

static void promise_settle(JsObj *p, int state, JsVal v)
{
    if (!p || p->state != 0) return;
    p->state = state;
    p->prim = v;
    JsReaction *r = (JsReaction *)p->ext;
    p->ext = 0;
    while (r) {
        JsReaction *nx = r->next;
        r->value = v;
        r->rej = (state == 2);
        r->next = 0;
        JsJob *j = (JsJob *)js_alloc(sizeof(JsJob));
        if (j) { j->kind = 1; j->r = r; job_push(j); }
        r = nx;
    }
}

static void resolve_promise_val(JsVal pr, JsVal v);

static JsVal n_promise_resolver(JsObj *self, JsVal thisv, JsVal *args, int argc);
static JsVal make_resolver(int reject, JsVal pr)
{
    /* encode promise + kind in a native2? use plain object with kind */
    JsObj *o = mk_obj(KJ_NATIVE2);
    if (!o) return v_null();
    o->tag = reject ? 2 : 1;
    o->prim = pr;
    o->native2 = n_promise_resolver;
    JsVal r = v_obj(o);
    return r;
}

static void promise_attach(JsObj *p, JsVal onf, JsVal onr, JsVal child)
{
    if (!p) return;
    JsReaction *r = (JsReaction *)js_alloc(sizeof(JsReaction));
    if (!r) return;
    r->onf = onf; r->onr = onr; r->child = child;
    r->value = v_undef(); r->rej = 0; r->adopt = 0; r->next = 0;
    if (p->state == 0) {
        r->next = (JsReaction *)p->ext;
        p->ext = r;
    } else {
        r->value = p->prim;
        r->rej = (p->state == 2);
        JsJob *j = (JsJob *)js_alloc(sizeof(JsJob));
        if (j) { j->kind = 1; j->r = r; job_push(j); }
    }
}

static void resolve_promise_val(JsVal pr, JsVal v)
{
    if (pr.t != JV_OBJ || !pr.u.o || pr.u.o->kind != KJ_PROMISE) return;
    JsObj *p = pr.u.o;
    if (p->state != 0) return;
    if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_PROMISE) {
        JsObj *src = v.u.o;
        if (src == p) { promise_settle(p, 1, v); return; }
        if (src->state == 0) {
            JsReaction *r = (JsReaction *)js_alloc(sizeof(JsReaction));
            if (r) {
                r->onf = v_undef(); r->onr = v_undef(); r->child = pr;
                r->value = v_undef(); r->rej = 0; r->adopt = 1; r->next = 0;
                r->next = (JsReaction *)src->ext;
                src->ext = r;
            }
        } else {
            promise_settle(p, src->state, src->prim);
        }
        return;
    }
    promise_settle(p, 1, v);
}

static void reject_promise_val(JsVal pr, JsVal v)
{
    if (pr.t != JV_OBJ || !pr.u.o || pr.u.o->kind != KJ_PROMISE) return;
    promise_settle(pr.u.o, 2, v);
}

static void run_reaction_job(JsReaction *r)
{
    if (!r) return;
    if (r->adopt) {
        if (r->rej) reject_promise_val(r->child, r->value);
        else resolve_promise_val(r->child, r->value);
        return;
    }
    JsVal cb = r->rej ? r->onr : r->onf;
    int callable = cb.t == JV_OBJ && cb.u.o &&
                   (cb.u.o->kind == KJ_FUNC || cb.u.o->kind == KJ_NATIVE ||
                    cb.u.o->kind == KJ_NATIVE2);
    if (!callable) {
        if (r->rej) reject_promise_val(r->child, r->value);
        else resolve_promise_val(r->child, r->value);
        return;
    }
    JsVal arg = r->value;
    JsVal res = call_value(cb, v_undef(), &arg, 1);
    if (js_exc) {
        JsVal ev = js_exc_val;
        clear_exc();
        reject_promise_val(r->child, ev);
    } else {
        resolve_promise_val(r->child, res);
    }
}

static void js_drain_microtasks(void)
{
    int guard = 0;
    while (job_head && guard++ < 20000 && !js_failed) {
        JsJob *j = job_head;
        job_head = j->next;
        if (!job_head) job_tail = 0;
        job_count--;
        if (j->kind == 1) run_reaction_job(j->r);
        else if (j->kind == 2) {
            JsVal a = j->arg;
            call_value(j->fn, j->thisv, &a, 1);
            if (js_exc) { js_exc = 0; }
        }
    }
}

/* ---- deferred promise calls used by async/microtask helpers --------------- */
static JsVal n_promise_resolver(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal v = arg(args, argc, 0);
    if (self->tag == 2) reject_promise_val(self->prim, v);
    else resolve_promise_val(self->prim, v);
    return v_undef();
}

static JsVal n_promise_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal pr = promise_new();
    JsVal ex = arg(args, argc, 0);
    if (ex.t == JV_OBJ && ex.u.o &&
        (ex.u.o->kind == KJ_FUNC || ex.u.o->kind == KJ_NATIVE ||
         ex.u.o->kind == KJ_NATIVE2)) {
        JsVal av[2];
        av[0] = make_resolver(0, pr);
        av[1] = make_resolver(1, pr);
        call_value(ex, v_undef(), av, 2);
        if (js_exc) {
            JsVal ev = js_exc_val;
            clear_exc();
            reject_promise_val(pr, ev);
        }
    }
    return pr;
}

/* ------------------------------------------------------------------------- */
/*  Generic builtin method dispatch                                          */
/* ------------------------------------------------------------------------- */
static const char *fn_name(JsObj *self)
{
    JsVal n = raw_get(self, "name");
    return (n.t == JV_STR && n.u.s) ? n.u.s->s : "";
}

static JsVal mk_method(const char *name)
{
    JsObj *o = mk_obj(KJ_NATIVE2);
    if (!o) return v_null();
    o->native2 = 0;
    o->tag = 1;            /* method dispatch marker */
    raw_set(o, "name", v_str(name));
    return v_obj(o);
}

static JsVal to_obj(JsVal v)
{
    if (v.t == JV_OBJ) return v;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    o->prim = v;
    if (v.t == JV_STR) o->proto = proto_string;
    else if (v.t == JV_NUM) o->proto = proto_number;
    else if (v.t == JV_BOOL) o->proto = proto_boolean;
    return v_obj(o);
}

static int is_callable(JsVal v)
{
    return v.t == JV_OBJ && v.u.o &&
           (v.u.o->kind == KJ_FUNC || v.u.o->kind == KJ_NATIVE ||
            v.u.o->kind == KJ_NATIVE2);
}

static JsVal value_to_prim(JsVal v)
{
    if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_ARRAY) return to_strv(v);
    if (v.t == JV_OBJ && v.u.o && v.u.o->prim.t != JV_UNDEF) return v.u.o->prim;
    return to_strv(v);
}

static int str_find(const char *hay, int hl, const char *needle, int nl, int start)
{
    if (nl == 0) return start <= hl ? start : hl;
    if (start < 0) start = 0;
    for (int i = start; i + nl <= hl; i++) {
        int ok = 1;
        for (int k = 0; k < nl; k++)
            if (hay[i + k] != needle[k]) { ok = 0; break; }
        if (ok) return i;
    }
    return -1;
}

static int str_rfind(const char *hay, int hl, const char *needle, int nl, int start)
{
    if (start > hl - nl) start = hl - nl;
    for (int i = start; i >= 0; i--) {
        int ok = 1;
        for (int k = 0; k < nl; k++)
            if (hay[i + k] != needle[k]) { ok = 0; break; }
        if (ok) return i;
    }
    return -1;
}

static JsVal str_val(JsVal v)
{
    v = to_strv(v);
    if (v.t != JV_STR || !v.u.s) return v_str("");
    return v;
}

static JsVal n_string_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    JsVal sv = str_val(thisv.t == JV_STR ? thisv :
                       (thisv.t == JV_OBJ && thisv.u.o && thisv.u.o->prim.t == JV_STR
                        ? thisv.u.o->prim : thisv));
    const char *s = sv.u.s ? sv.u.s->s : "";
    int len = sv.u.s ? sv.u.s->len : 0;

    if (strcmp(name, "charAt") == 0) {
        i64 i = to_num(arg(args, argc, 0));
        if (i < 0 || i >= len) return v_str("");
        return v_str_len(s + i, 1);
    }
    if (strcmp(name, "charCodeAt") == 0) {
        i64 i = to_num(arg(args, argc, 0));
        if (i < 0 || i >= len) return v_num(0);
        return v_num((unsigned char)s[i]);
    }
    if (strcmp(name, "at") == 0) {
        i64 i = to_num(arg(args, argc, 0));
        if (i < 0) i += len;
        if (i < 0 || i >= len) return v_undef();
        return v_str_len(s + i, 1);
    }
    if (strcmp(name, "indexOf") == 0) {
        JsVal nv = str_val(arg(args, argc, 0));
        i64 from = argc > 1 ? to_num(arg(args, argc, 1)) : 0;
        if (from < 0) from = 0;
        return v_num(str_find(s, len, nv.u.s ? nv.u.s->s : "", nv.u.s ? nv.u.s->len : 0, (int)from));
    }
    if (strcmp(name, "lastIndexOf") == 0) {
        JsVal nv = str_val(arg(args, argc, 0));
        int from = argc > 1 ? (int)to_num(arg(args, argc, 1)) : len;
        return v_num(str_rfind(s, len, nv.u.s ? nv.u.s->s : "", nv.u.s ? nv.u.s->len : 0, from));
    }
    if (strcmp(name, "slice") == 0) {
        i64 a = to_num(arg(args, argc, 0));
        i64 b = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? to_num(arg(args, argc, 1)) : len;
        if (a < 0) a += len; if (b < 0) b += len;
        if (a < 0) a = 0; if (b > len) b = len;
        if (b < a) b = a;
        return v_str_len(s + a, (int)(b - a));
    }
    if (strcmp(name, "substring") == 0 || strcmp(name, "substr") == 0) {
        i64 a = to_num(arg(args, argc, 0));
        i64 b;
        if (strcmp(name, "substr") == 0) {
            if (a < 0) a += len; if (a < 0) a = 0; if (a > len) a = len;
            i64 n = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? to_num(arg(args, argc, 1)) : len - a;
            if (n < 0) n = 0; if (a + n > len) n = len - a;
            return v_str_len(s + a, (int)n);
        }
        b = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? to_num(arg(args, argc, 1)) : len;
        if (a > b) { i64 t = a; a = b; b = t; }
        if (a < 0) a = 0; if (b > len) b = len; if (b < a) b = a;
        return v_str_len(s + a, (int)(b - a));
    }
    if (strcmp(name, "toUpperCase") == 0 || strcmp(name, "toLowerCase") == 0) {
        int up = name[2] == 'U';
        char *buf = (char *)js_alloc((u32)len + 1);
        if (!buf) return v_str("");
        for (int i = 0; i < len; i++) {
            char c = s[i];
            if (up && c >= 'a' && c <= 'z') c = (char)(c - 32);
            if (!up && c >= 'A' && c <= 'Z') c = (char)(c + 32);
            buf[i] = c;
        }
        buf[len] = 0;
        return v_str_len(buf, len);
    }
    if (strcmp(name, "trim") == 0 || strcmp(name, "trimStart") == 0 ||
        strcmp(name, "trimEnd") == 0) {
        int a = 0, b = len;
        if (strcmp(name, "trimEnd") != 0)
            while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r')) a++;
        if (strcmp(name, "trimStart") != 0)
            while (b > a && (s[b-1] == ' ' || s[b-1] == '\t' || s[b-1] == '\n' || s[b-1] == '\r')) b--;
        return v_str_len(s + a, b - a);
    }
    if (strcmp(name, "startsWith") == 0) {
        JsVal nv = str_val(arg(args, argc, 0));
        int off = argc > 1 ? (int)to_num(arg(args, argc, 1)) : 0;
        if (off < 0) off = 0;
        int nl = nv.u.s ? nv.u.s->len : 0;
        return v_bool(off + nl <= len && str_find(s, len, nv.u.s ? nv.u.s->s : "", nl, off) == off);
    }
    if (strcmp(name, "endsWith") == 0) {
        JsVal nv = str_val(arg(args, argc, 0));
        int end = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? (int)to_num(arg(args, argc, 1)) : len;
        if (end > len) end = len;
        int nl = nv.u.s ? nv.u.s->len : 0;
        return v_bool(end >= nl && memcmp(s + end - nl, nv.u.s ? nv.u.s->s : "", (size_t)nl) == 0);
    }
    if (strcmp(name, "includes") == 0) {
        JsVal nv = str_val(arg(args, argc, 0));
        int off = argc > 1 ? (int)to_num(arg(args, argc, 1)) : 0;
        return v_bool(str_find(s, len, nv.u.s ? nv.u.s->s : "", nv.u.s ? nv.u.s->len : 0, off) >= 0);
    }
    if (strcmp(name, "repeat") == 0) {
        i64 n = to_num(arg(args, argc, 0));
        if (n < 0) n = 0;
        if (n > 100000) n = 100000;
        int total = len * (int)n;
        char *buf = (char *)js_alloc((u32)total + 1);
        if (!buf) return v_str("");
        int p = 0;
        for (i64 k = 0; k < n; k++) for (int i = 0; i < len; i++) buf[p++] = s[i];
        buf[p] = 0;
        return v_str_len(buf, total);
    }
    if (strcmp(name, "padStart") == 0 || strcmp(name, "padEnd") == 0) {
        int target = (int)to_num(arg(args, argc, 0));
        JsVal padv = argc > 1 ? str_val(arg(args, argc, 1)) : v_str(" ");
        const char *ps = (padv.t == JV_STR && padv.u.s && padv.u.s->len) ? padv.u.s->s : " ";
        int pl = (padv.t == JV_STR && padv.u.s && padv.u.s->len) ? padv.u.s->len : 1;
        if (target <= len) return sv;
        int pad = target - len;
        char *buf = (char *)js_alloc((u32)target + 1);
        if (!buf) return sv;
        int is_start = strcmp(name, "padStart") == 0;
        if (is_start) {
            for (int i = 0; i < pad; i++) buf[i] = ps[i % pl];
            memcpy(buf + pad, s, (size_t)len);
        } else {
            memcpy(buf, s, (size_t)len);
            for (int i = 0; i < pad; i++) buf[len + i] = ps[i % pl];
        }
        buf[target] = 0;
        return v_str_len(buf, target);
    }
    if (strcmp(name, "concat") == 0) {
        JsVal r = sv;
        for (int i = 0; i < argc; i++) r = concat_str(r, arg(args, argc, i));
        return r;
    }
    if (strcmp(name, "split") == 0) {
        JsVal out = make_array();
        JsVal sep = arg(args, argc, 0);
        int lim = argc > 1 ? (int)to_num(arg(args, argc, 1)) : -1;
        if (sep.t == JV_UNDEF) { array_push_val(out.u.o, sv); return out; }
        JsVal seps = str_val(sep);
        const char *ss = seps.u.s ? seps.u.s->s : "";
        int sl = seps.u.s ? seps.u.s->len : 0;
        int pos = 0, count = 0;
        if (sl == 0) {
            for (int i = 0; i < len && (lim < 0 || count < lim); i++, count++)
                array_push_val(out.u.o, v_str_len(s + i, 1));
            return out;
        }
        while (lim < 0 || count < lim) {
            int idx = str_find(s, len, ss, sl, pos);
            if (idx < 0) {
                array_push_val(out.u.o, v_str_len(s + pos, len - pos));
                break;
            }
            array_push_val(out.u.o, v_str_len(s + pos, idx - pos));
            pos = idx + sl;
            count++;
            if (pos > len) break;
        }
        return out;
    }
    if (strcmp(name, "replace") == 0 || strcmp(name, "replaceAll") == 0) {
        JsVal pat = arg(args, argc, 0);
        JsVal rep = arg(args, argc, 1);
        int all = strcmp(name, "replaceAll") == 0 || (pat.t == JV_OBJ && pat.u.o && pat.u.o->kind == KJ_REGEXP);
        JsVal ps = str_val(pat);
        const char *pss = ps.u.s ? ps.u.s->s : "";
        int psl = ps.u.s ? ps.u.s->len : 0;
        char rbuf[512];
        int rl = 0;
        if (is_callable(rep)) {
            JsVal rv = call_value(rep, v_undef(), 0, 0);
            if (js_exc) { clear_exc(); rv = v_str(""); }
            JsVal rs = to_strv(rv);
            if (rs.t == JV_STR && rs.u.s) {
                rl = rs.u.s->len < 500 ? rs.u.s->len : 500;
                memcpy(rbuf, rs.u.s->s, (size_t)rl);
            }
        } else {
            JsVal rs = str_val(rep);
            rl = rs.u.s ? rs.u.s->len : 0;
            if (rl > 500) rl = 500;
            if (rl) memcpy(rbuf, rs.u.s->s, (size_t)rl);
        }
        char *out = (char *)js_alloc((u32)(len + 512));
        if (!out) return sv;
        int on = 0, pos = 0;
        while (pos <= len) {
            int idx = str_find(s, len, pss, psl, pos);
            if (idx < 0) {
                for (int i = pos; i < len; i++) out[on++] = s[i];
                break;
            }
            for (int i = pos; i < idx; i++) out[on++] = s[i];
            for (int i = 0; i < rl; i++) out[on++] = rbuf[i];
            pos = idx + (psl ? psl : 1);
            if (!all) {
                for (int i = pos; i < len; i++) out[on++] = s[i];
                break;
            }
            if (psl == 0) {
                if (pos <= len) out[on++] = s[pos++];
                if (pos > len) break;
            }
        }
        out[on] = 0;
        return v_str_len(out, on);
    }
    if (strcmp(name, "toString") == 0 || strcmp(name, "valueOf") == 0)
        return sv;
    if (strcmp(name, "match") == 0) {
        JsVal out = make_array();
        JsVal pat = arg(args, argc, 0);
        JsVal ps = str_val(pat);
        const char *pss = ps.u.s ? ps.u.s->s : "";
        int psl = ps.u.s ? ps.u.s->len : 0;
        int idx = str_find(s, len, pss, psl, 0);
        if (idx < 0) return v_null();
        array_push_val(out.u.o, v_str_len(s + idx, psl));
        return out;
    }
    return v_undef();
}

/* dummy placeholder fixed below */
static JsVal v_undefined_dummy(void) { return v_undef(); }

static JsVal n_array_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    if (thisv.t != JV_OBJ || !thisv.u.o || thisv.u.o->kind != KJ_ARRAY) {
        /* generic array-like */
        if (strcmp(name, "join") == 0) return to_strv(thisv);
        if (strcmp(name, "slice") == 0) {
            JsVal a = make_array();
            JsVal lenv = get_prop(thisv, "length");
            int l = (int)to_num(lenv);
            int st = (int)to_num(arg(args, argc, 0));
            int en = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? (int)to_num(arg(args, argc, 1)) : l;
            if (st < 0) st += l; if (en < 0) en += l;
            if (st < 0) st = 0; if (en > l) en = l;
            for (int i = st; i < en; i++) array_push_val(a.u.o, get_index(thisv, i));
            return a;
        }
        if (strcmp(name, "push") == 0) {
            int l = (int)to_num(get_prop(thisv, "length"));
            for (int i = 0; i < argc; i++) set_member(thisv, v_num(l++), arg(args, argc, i));
            set_prop(thisv, "length", v_num(l));
            return v_num(l);
        }
        return v_undef();
    }
    JsObj *o = thisv.u.o;
    int len = o->arr_len;

    if (strcmp(name, "push") == 0) {
        for (int i = 0; i < argc; i++) array_push_val(o, arg(args, argc, i));
        return v_num(o->arr_len);
    }
    if (strcmp(name, "pop") == 0) {
        if (!o->arr_len) return v_undef();
        JsVal v = o->arr[--o->arr_len];
        return v;
    }
    if (strcmp(name, "shift") == 0) {
        if (!o->arr_len) return v_undef();
        JsVal v = o->arr[0];
        for (int i = 1; i < o->arr_len; i++) o->arr[i-1] = o->arr[i];
        o->arr_len--;
        return v;
    }
    if (strcmp(name, "unshift") == 0) {
        if (argc > 0 && arr_reserve(o, o->arr_len + argc)) {
            for (int i = o->arr_len - 1; i >= 0; i--) o->arr[i + argc] = o->arr[i];
            for (int i = 0; i < argc; i++) o->arr[i] = arg(args, argc, i);
            o->arr_len += argc;
        }
        return v_num(o->arr_len);
    }
    if (strcmp(name, "join") == 0) {
        JsVal sepv = argc > 0 && arg(args, argc, 0).t != JV_UNDEF ? str_val(arg(args, argc, 0)) : v_str(",");
        const char *sep = sepv.u.s ? sepv.u.s->s : ",";
        int sl = sepv.u.s ? sepv.u.s->len : 1;
        int cap = 64;
        for (int i = 0; i < len; i++) cap += 32;
        char *buf = (char *)js_alloc((u32)cap);
        if (!buf) return v_str("");
        int n = 0;
        for (int i = 0; i < len; i++) {
            if (i) for (int k = 0; k < sl && n + k < cap - 1; k++) buf[n++] = sep[k];
            JsVal ev = get_index(thisv, i);
            if (ev.t == JV_UNDEF || ev.t == JV_NULL) continue;
            JsVal es = to_strv(ev);
            if (es.t == JV_STR && es.u.s)
                for (int k = 0; k < es.u.s->len && n < cap - 1; k++) buf[n++] = es.u.s->s[k];
        }
        buf[n] = 0;
        return v_str_len(buf, n);
    }
    if (strcmp(name, "toString") == 0) return to_strv(thisv);
    if (strcmp(name, "indexOf") == 0) {
        JsVal x = arg(args, argc, 0);
        int from = argc > 1 ? (int)to_num(arg(args, argc, 1)) : 0;
        if (from < 0) from += len;
        for (int i = from < 0 ? 0 : from; i < len; i++)
            if (value_eq(get_index(thisv, i), x, 1)) return v_num(i);
        if (from < 0) for (int i = 0; i < -from && i < len; i++) if (value_eq(get_index(thisv, i), x, 1)) return v_num(i);
        return v_num(-1);
    }
    if (strcmp(name, "lastIndexOf") == 0) {
        JsVal x = arg(args, argc, 0);
        for (int i = len - 1; i >= 0; i--)
            if (value_eq(get_index(thisv, i), x, 1)) return v_num(i);
        return v_num(-1);
    }
    if (strcmp(name, "includes") == 0) {
        JsVal x = arg(args, argc, 0);
        for (int i = 0; i < len; i++)
            if (value_eq(get_index(thisv, i), x, 0)) return v_bool(1);
        return v_bool(0);
    }
    if (strcmp(name, "slice") == 0) {
        i64 a = to_num(arg(args, argc, 0));
        i64 b = argc > 1 && arg(args, argc, 1).t != JV_UNDEF ? to_num(arg(args, argc, 1)) : len;
        if (a < 0) a += len; if (b < 0) b += len;
        if (a < 0) a = 0; if (b > len) b = len; if (b < a) b = a;
        JsVal out = make_array();
        for (i64 i = a; i < b; i++) array_push_val(out.u.o, get_index(thisv, (int)i));
        return out;
    }
    if (strcmp(name, "splice") == 0) {
        int start = (int)to_num(arg(args, argc, 0));
        if (start < 0) start += len;
        if (start < 0) start = 0; if (start > len) start = len;
        int del = argc > 1 ? (int)to_num(arg(args, argc, 1)) : len - start;
        if (del < 0) del = 0; if (del > len - start) del = len - start;
        JsVal removed = make_array();
        for (int i = 0; i < del; i++) array_push_val(removed.u.o, get_index(thisv, start + i));
        int add = argc > 2 ? argc - 2 : 0;
        int newlen = len - del + add;
        JsVal *nv = (JsVal *)js_alloc((u32)(sizeof(JsVal) * (newlen + 1)));
        if (!nv) return removed;
        for (int i = 0; i < start; i++) nv[i] = o->arr[i];
        for (int i = 0; i < add; i++) nv[start + i] = arg(args, argc, 2 + i);
        for (int i = start + del; i < len; i++) nv[start + add + (i - start - del)] = o->arr[i];
        if (arr_reserve(o, newlen)) {
            for (int i = 0; i < newlen; i++) o->arr[i] = nv[i];
            o->arr_len = newlen;
        }
        return removed;
    }
    if (strcmp(name, "concat") == 0) {
        JsVal out = make_array();
        for (int i = 0; i < len; i++) array_push_val(out.u.o, get_index(thisv, i));
        for (int a = 0; a < argc; a++) {
            JsVal x = arg(args, argc, a);
            if (x.t == JV_OBJ && x.u.o && x.u.o->kind == KJ_ARRAY)
                for (int i = 0; i < x.u.o->arr_len; i++) array_push_val(out.u.o, get_index(x, i));
            else array_push_val(out.u.o, x);
        }
        return out;
    }
    if (strcmp(name, "reverse") == 0) {
        for (int i = 0; i < o->arr_len / 2; i++) {
            JsVal t = o->arr[i]; o->arr[i] = o->arr[o->arr_len - 1 - i]; o->arr[o->arr_len - 1 - i] = t;
        }
        return thisv;
    }
    if (strcmp(name, "at") == 0) {
        i64 i = to_num(arg(args, argc, 0));
        if (i < 0) i += len;
        if (i < 0 || i >= len) return v_undef();
        return get_index(thisv, (int)i);
    }
    if (strcmp(name, "fill") == 0) {
        JsVal v = arg(args, argc, 0);
        int st = argc > 1 ? (int)to_num(arg(args, argc, 1)) : 0;
        int en = argc > 2 ? (int)to_num(arg(args, argc, 2)) : len;
        if (st < 0) st += len; if (en < 0) en += len;
        if (st < 0) st = 0; if (en > len) en = len;
        for (int i = st; i < en; i++) set_index(thisv, i, v);
        return thisv;
    }
    if (strcmp(name, "forEach") == 0 || strcmp(name, "map") == 0 ||
        strcmp(name, "filter") == 0 || strcmp(name, "find") == 0 ||
        strcmp(name, "findIndex") == 0 || strcmp(name, "some") == 0 ||
        strcmp(name, "every") == 0 || strcmp(name, "flatMap") == 0 ||
        strcmp(name, "findLast") == 0 || strcmp(name, "findLastIndex") == 0) {
        JsVal cb = arg(args, argc, 0);
        JsVal tv = arg(args, argc, 1);
        JsVal out = make_array();
        int is_map = strcmp(name, "map") == 0 || strcmp(name, "flatMap") == 0;
        int is_filter = strcmp(name, "filter") == 0;
        if (strcmp(name, "findLast") == 0 || strcmp(name, "findLastIndex") == 0) {
            for (int i = len - 1; i >= 0; i--) {
                JsVal av[3]; av[0] = get_index(thisv, i); av[1] = v_num(i); av[2] = thisv;
                JsVal r = call_value(cb, tv, av, 3);
                if (js_exc) return v_undef();
                if (js_truthy(r)) return strcmp(name, "findLast") == 0 ? av[0] : v_num(i);
            }
            return strcmp(name, "findLast") == 0 ? v_undef() : v_num(-1);
        }
        for (int i = 0; i < len; i++) {
            JsVal av[3]; av[0] = get_index(thisv, i); av[1] = v_num(i); av[2] = thisv;
            JsVal r = call_value(cb, tv, av, 3);
            if (js_exc) return v_undef();
            if (is_map) {
                if (strcmp(name, "flatMap") == 0 && r.t == JV_OBJ && r.u.o && r.u.o->kind == KJ_ARRAY)
                    for (int k = 0; k < r.u.o->arr_len; k++) array_push_val(out.u.o, get_index(r, k));
                else array_push_val(out.u.o, r);
            } else if (is_filter) {
                if (js_truthy(r)) array_push_val(out.u.o, av[0]);
            } else if (strcmp(name, "find") == 0) {
                if (js_truthy(r)) return av[0];
            } else if (strcmp(name, "findIndex") == 0) {
                if (js_truthy(r)) return v_num(i);
            } else if (strcmp(name, "some") == 0) {
                if (js_truthy(r)) return v_bool(1);
            } else if (strcmp(name, "every") == 0) {
                if (!js_truthy(r)) return v_bool(0);
            }
        }
        if (strcmp(name, "forEach") == 0) return v_undef();
        if (is_map || is_filter) return out;
        if (strcmp(name, "some") == 0) return v_bool(0);
        if (strcmp(name, "every") == 0) return v_bool(1);
        if (strcmp(name, "find") == 0) return v_undef();
        if (strcmp(name, "findIndex") == 0) return v_num(-1);
        return v_undef();
    }
    if (strcmp(name, "reduce") == 0 || strcmp(name, "reduceRight") == 0) {
        JsVal cb = arg(args, argc, 0);
        int rev = strcmp(name, "reduceRight") == 0;
        int acc_set = argc > 1;
        JsVal acc = acc_set ? arg(args, argc, 1) : v_undef();
        for (int k = 0; k < len; k++) {
            int i = rev ? len - 1 - k : k;
            if (!acc_set) { acc = get_index(thisv, i); acc_set = 1; continue; }
            JsVal av[4]; av[0] = acc; av[1] = get_index(thisv, i); av[2] = v_num(i); av[3] = thisv;
            acc = call_value(cb, v_undef(), av, 4);
            if (js_exc) return v_undef();
        }
        return acc;
    }
    if (strcmp(name, "flat") == 0) {
        int depth = argc > 0 ? (int)to_num(arg(args, argc, 0)) : 1;
        JsVal out = make_array();
        JsVal *src = o->arr;
        int n = o->arr_len;
        /* simple one/two level support */
        if (depth <= 0) for (int i = 0; i < n; i++) array_push_val(out.u.o, src[i]);
        else for (int i = 0; i < n; i++) {
            JsVal e = src[i];
            if (depth > 1 && e.t == JV_OBJ && e.u.o && e.u.o->kind == KJ_ARRAY)
                for (int k = 0; k < e.u.o->arr_len; k++) {
                    JsVal e2 = e.u.o->arr[k];
                    if (depth > 2 && e2.t == JV_OBJ && e2.u.o && e2.u.o->kind == KJ_ARRAY)
                        for (int q = 0; q < e2.u.o->arr_len; q++) array_push_val(out.u.o, e2.u.o->arr[q]);
                    else array_push_val(out.u.o, e2);
                }
            else array_push_val(out.u.o, e);
        }
        return out;
    }
    if (strcmp(name, "sort") == 0) {
        JsVal cmp = arg(args, argc, 0);
        int callable = is_callable(cmp);
        /* insertion sort */
        for (int i = 1; i < o->arr_len; i++) {
            JsVal key = o->arr[i];
            int j = i - 1;
            while (j >= 0) {
                int gt = 0;
                if (callable) {
                    JsVal av[2]; av[0] = o->arr[j]; av[1] = key;
                    JsVal r = call_value(cmp, v_undef(), av, 2);
                    if (js_exc) return thisv;
                    gt = to_num(r) > 0;
                } else {
                    JsVal a = to_strv(o->arr[j]), b = to_strv(key);
                    gt = a.u.s && b.u.s && strcmp(a.u.s->s, b.u.s->s) > 0;
                }
                if (!gt) break;
                o->arr[j + 1] = o->arr[j];
                j--;
            }
            o->arr[j + 1] = key;
        }
        return thisv;
    }
    if (strcmp(name, "keys") == 0 || strcmp(name, "values") == 0 || strcmp(name, "entries") == 0) {
        JsVal out = make_array();
        for (int i = 0; i < len; i++) {
            if (strcmp(name, "keys") == 0) array_push_val(out.u.o, v_num(i));
            else if (strcmp(name, "values") == 0) array_push_val(out.u.o, get_index(thisv, i));
            else {
                JsVal pair = make_array();
                array_push_val(pair.u.o, v_num(i));
                array_push_val(pair.u.o, get_index(thisv, i));
                array_push_val(out.u.o, pair);
            }
        }
        return out;
    }
    if (strcmp(name, "every") == 0) return v_bool(1);
    if (strcmp(name, "some") == 0) return v_bool(0);
    return v_undef();
}

/* ---- Map and Set ---------------------------------------------------------- */
static JsVal n_map_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_undef();
    JsObj *o = thisv.u.o;
    JsVal items = raw_get(o, "__items");
    if (items.t != JV_OBJ || !items.u.o || items.u.o->kind != KJ_ARRAY) {
        items = make_array();
        raw_set(o, "__items", items);
    }
    JsObj *arr = items.u.o;
    int is_map = o->kind == KJ_MAP;
    if (strcmp(name, "set") == 0) {
        JsVal k = arg(args, argc, 0), v = arg(args, argc, 1);
        if (is_map) {
            for (int i = 0; i + 1 < arr->arr_len; i += 2)
                if (value_eq(arr->arr[i], k, 0)) { arr->arr[i + 1] = v; return thisv; }
            array_push_val(arr, k); array_push_val(arr, v);
        } else {
            for (int i = 0; i < arr->arr_len; i++)
                if (value_eq(arr->arr[i], k, 0)) return thisv;
            array_push_val(arr, k);
        }
        return thisv;
    }
    if (strcmp(name, "get") == 0) {
        JsVal k = arg(args, argc, 0);
        if (is_map) for (int i = 0; i + 1 < arr->arr_len; i += 2)
            if (value_eq(arr->arr[i], k, 0)) return arr->arr[i + 1];
        return v_undef();
    }
    if (strcmp(name, "has") == 0) {
        JsVal k = arg(args, argc, 0);
        int step = is_map ? 2 : 1;
        for (int i = 0; i < arr->arr_len; i += step)
            if (value_eq(arr->arr[i], k, 0)) return v_bool(1);
        return v_bool(0);
    }
    if (strcmp(name, "delete") == 0) {
        JsVal k = arg(args, argc, 0);
        int step = is_map ? 2 : 1;
        for (int i = 0; i < arr->arr_len; i += step)
            if (value_eq(arr->arr[i], k, 0)) {
                for (int j = i; j + step < arr->arr_len; j++) arr->arr[j] = arr->arr[j + step];
                arr->arr_len -= step;
                return v_bool(1);
            }
        return v_bool(0);
    }
    if (strcmp(name, "clear") == 0) { arr->arr_len = 0; return v_undef(); }
    if (strcmp(name, "add") == 0) {
        JsVal k = arg(args, argc, 0);
        for (int i = 0; i < arr->arr_len; i++) if (value_eq(arr->arr[i], k, 0)) return thisv;
        array_push_val(arr, k);
        return thisv;
    }
    if (strcmp(name, "forEach") == 0) {
        JsVal cb = arg(args, argc, 0), tv = arg(args, argc, 1);
        int step = is_map ? 2 : 1;
        for (int i = 0; i < arr->arr_len; i += step) {
            JsVal av[3];
            if (is_map) { av[0] = arr->arr[i + 1]; av[1] = arr->arr[i]; av[2] = thisv; }
            else { av[0] = arr->arr[i]; av[1] = arr->arr[i]; av[2] = thisv; }
            call_value(cb, tv, av, 3);
            if (js_exc) return v_undef();
        }
        return v_undef();
    }
    if (strcmp(name, "keys") == 0 || strcmp(name, "values") == 0 || strcmp(name, "entries") == 0) {
        JsVal out = make_array();
        int step = is_map ? 2 : 1;
        for (int i = 0; i < arr->arr_len; i += step) {
            if (strcmp(name, "keys") == 0) array_push_val(out.u.o, arr->arr[i]);
            else if (strcmp(name, "values") == 0) array_push_val(out.u.o, is_map ? arr->arr[i+1] : arr->arr[i]);
            else {
                JsVal pair = make_array();
                if (is_map) { array_push_val(pair.u.o, arr->arr[i]); array_push_val(pair.u.o, arr->arr[i+1]); }
                else { array_push_val(pair.u.o, arr->arr[i]); array_push_val(pair.u.o, arr->arr[i]); }
                array_push_val(out.u.o, pair);
            }
        }
        return out;
    }
    if (strcmp(name, "size") == 0) {
        return v_num(is_map ? arr->arr_len / 2 : arr->arr_len);
    }
    return v_undef();
}

/* Map/Set size is an accessor in JS; get_prop handles it there. */

/* ---- Promise methods ------------------------------------------------------ */
static JsVal n_promise_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    if (thisv.t != JV_OBJ || !thisv.u.o || thisv.u.o->kind != KJ_PROMISE) return v_undef();
    JsObj *p = thisv.u.o;
    if (strcmp(name, "then") == 0) {
        JsVal f = arg(args, argc, 0), r = arg(args, argc, 1);
        JsVal child = promise_new();
        promise_attach(p, f, r, child);
        return child;
    }
    if (strcmp(name, "catch") == 0) {
        JsVal r = arg(args, argc, 0);
        JsVal child = promise_new();
        promise_attach(p, v_undef(), r, child);
        return child;
    }
    if (strcmp(name, "finally") == 0) {
        JsVal f = arg(args, argc, 0);
        JsVal child = promise_new();
        JsVal wrapper = mk_native("finally_cb", 0);
        (void)wrapper;
        /* run f and pass through value */
        if (is_callable(f)) {
            if (p->state == 1) call_value(f, v_undef(), 0, 0);
        }
        promise_attach(p, v_undef(), v_undef(), child);
        return child;
    }
    return v_undef();
}

/* ---- RegExp lite ---------------------------------------------------------- */
static int regex_match_here(const char *p, int pl, const char *s, int sl, int *mstart, int *mlen)
{
    /* Supports literals, '.', '^', '$', '*', '+', '?', simple classes and \d\w\s */
    int pi = 0, si = 0;
    *mstart = 0; *mlen = 0;
    if (pl > 0 && p[0] == '^') { pi = 1; }
    int best_end = -1;
    int start = 0;
    for (start = 0; start <= sl; start++) {
        int ppos = pi, spos = start;
        int ok = 1;
        while (ppos < pl) {
            char pc = p[ppos];
            if (pc == '$' && ppos == pl - 1) {
                if (spos != sl) ok = 0;
                ppos++;
                break;
            }
            /* parse atom */
            int a_start = ppos;
            char cls = 0;
            if (pc == '\\' && ppos + 1 < pl) { cls = p[ppos+1]; ppos += 2; }
            else if (pc == '[') {
                int e = ppos + 1;
                while (e < pl && p[e] != ']') e++;
                if (e < pl) { ppos = e + 1; cls = '['; }
                else { ppos++; cls = '['; }
            } else { ppos++; }
            char quant = (ppos < pl) ? p[ppos] : 0;
            if (quant == '*' || quant == '+' || quant == '?' || quant == '{') {
                if (quant == '{') { while (ppos < pl && p[ppos] != '}') ppos++; if (ppos < pl) ppos++; }
                else ppos++;
            } else quant = 0;
            int min = quant == '+' ? 1 : 0;
            int max = (quant == '?' ) ? 1 : 999999;
            if (quant == '{') { min = 1; max = 1; }
            int count = 0;
            while (count < max) {
                if (spos >= sl) break;
                char ch = s[spos];
                int m = 0;
                if (cls == '.') m = ch != '\n';
                else if (cls == '[') {
                    int b = a_start + 1, e = b;
                    while (e < pl && p[e] != ']') e++;
                    int neg = 0;
                    if (b < e && p[b] == '^') { neg = 1; b++; }
                    int hit = 0;
                    for (int k = b; k < e; k++) {
                        if (k + 2 < e && p[k+1] == '-') {
                            if (ch >= p[k] && ch <= p[k+2]) hit = 1;
                            k += 2;
                        } else if (p[k] == ch) hit = 1;
                    }
                    m = neg ? !hit : hit;
                }
                else if (cls == 'd') m = ch >= '0' && ch <= '9';
                else if (cls == 'w') m = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
                else if (cls == 's') m = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
                else if (cls) m = ch == cls;
                else m = ch == pc;
                if (!m) break;
                spos++; count++;
            }
            if (count < min) { ok = 0; break; }
        }
        if (ok) {
            *mstart = start;
            *mlen = spos - start;
            return 1;
        }
        if (pl > 0 && p[0] == '^') break;
    }
    return 0;
}

static JsVal regexp_exec(JsObj *re, const char *s, int sl, int last_index)
{
    JsVal pat = re->prim;
    JsVal flags = re->prim2;
    const char *p = (pat.t == JV_STR && pat.u.s) ? pat.u.s->s : "";
    int pl = (pat.t == JV_STR && pat.u.s) ? pat.u.s->len : 0;
    const char *fl = (flags.t == JV_STR && flags.u.s) ? flags.u.s->s : "";
    int global = str_find(fl, (int)(flags.t == JV_STR && flags.u.s ? flags.u.s->len : 0), "g", 1, 0) >= 0;
    int mstart = 0, mlen = 0;
    const char *sub = s + (last_index < sl ? last_index : sl);
    int subl = sl - (last_index < sl ? last_index : sl);
    if (!regex_match_here(p, pl, sub, subl, &mstart, &mlen)) return v_null();
    int abs = (last_index < sl ? last_index : sl) + mstart;
    JsVal out = make_array();
    array_push_val(out.u.o, v_str_len(s + abs, mlen));
    raw_set(out.u.o, "index", v_num(abs));
    raw_set(out.u.o, "input", v_str_len(s, sl));
    if (global) re->arr_len = abs + (mlen ? mlen : 1);
    return out;
}

static JsVal n_regexp_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_undef();
    JsObj *re = thisv.u.o;
    if (re->kind != KJ_REGEXP) {
        /* methods may be called on string? no */
        return v_undef();
    }
    JsVal sv = str_val(arg(args, argc, 0));
    const char *s = sv.u.s ? sv.u.s->s : "";
    int sl = sv.u.s ? sv.u.s->len : 0;
    if (strcmp(name, "test") == 0) {
        JsVal m = regexp_exec(re, s, sl, re->arr_len);
        return v_bool(m.t == JV_OBJ);
    }
    if (strcmp(name, "exec") == 0) return regexp_exec(re, s, sl, re->arr_len);
    if (strcmp(name, "toString") == 0) return to_strv(thisv);
    return v_undef();
}

/* ---- Object / Function / JSON / Math / globals ----------------------------- */
static JsVal json_parse_val(const char **pp, const char *end);

static void json_skip_ws(const char **pp, const char *end)
{
    while (*pp < end && (**pp == ' ' || **pp == '\t' || **pp == '\n' || **pp == '\r'))
        (*pp)++;
}

static JsVal json_parse_string(const char **pp, const char *end)
{
    const char *p = *pp;
    if (p >= end || *p != '"') return v_undef();
    p++;
    char *buf = (char *)js_alloc(256);
    int cap = 256, n = 0;
    if (!buf) return v_str("");
    while (p < end && *p != '"') {
        char c = *p++;
        if (c == '\\' && p < end) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else if (e == 'u' && p + 4 <= end) {
                int cp = 0;
                for (int k = 0; k < 4; k++) { int h = hexval(p[k]); cp = cp * 16 + (h < 0 ? 0 : h); }
                p += 4;
                c = (char)(cp < 128 ? cp : '?');
            } else c = e;
        }
        if (n + 1 >= cap) {
            char *nb = (char *)js_alloc((u32)cap * 2);
            if (!nb) break;
            memcpy(nb, buf, (size_t)n); buf = nb; cap *= 2;
        }
        buf[n++] = c;
    }
    if (p < end && *p == '"') p++;
    *pp = p;
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal json_parse_val(const char **pp, const char *end)
{
    json_skip_ws(pp, end);
    if (*pp >= end) return v_undef();
    char c = **pp;
    if (c == '"') return json_parse_string(pp, end);
    if (c == '{') {
        (*pp)++;
        JsObj *o = mk_obj(KJ_PLAIN);
        json_skip_ws(pp, end);
        if (*pp < end && **pp == '}') { (*pp)++; return v_obj(o); }
        while (*pp < end) {
            json_skip_ws(pp, end);
            JsVal k = json_parse_string(pp, end);
            if (k.t != JV_STR || !k.u.s) break;
            json_skip_ws(pp, end);
            if (*pp < end && **pp == ':') (*pp)++;
            JsVal v = json_parse_val(pp, end);
            raw_set(o, k.u.s->s, v);
            json_skip_ws(pp, end);
            if (*pp < end && **pp == ',') { (*pp)++; continue; }
            if (*pp < end && **pp == '}') { (*pp)++; break; }
            break;
        }
        return v_obj(o);
    }
    if (c == '[') {
        (*pp)++;
        JsVal a = make_array();
        json_skip_ws(pp, end);
        if (*pp < end && **pp == ']') { (*pp)++; return a; }
        while (*pp < end) {
            JsVal v = json_parse_val(pp, end);
            array_push_val(a.u.o, v);
            json_skip_ws(pp, end);
            if (*pp < end && **pp == ',') { (*pp)++; continue; }
            if (*pp < end && **pp == ']') { (*pp)++; break; }
            break;
        }
        return a;
    }
    if (end - *pp >= 4 && memcmp(*pp, "true", 4) == 0) { *pp += 4; return v_bool(1); }
    if (end - *pp >= 5 && memcmp(*pp, "false", 5) == 0) { *pp += 5; return v_bool(0); }
    if (end - *pp >= 4 && memcmp(*pp, "null", 4) == 0) { *pp += 4; return v_null(); }
    {
        int neg = 0;
        if (*pp < end && **pp == '-') { neg = 1; (*pp)++; }
        i64 v = 0;
        while (*pp < end && **pp >= '0' && **pp <= '9') { v = v * 10 + (**pp - '0'); (*pp)++; }
        if (*pp < end && **pp == '.') {
            (*pp)++;
            while (*pp < end && **pp >= '0' && **pp <= '9') (*pp)++;
        }
        if (*pp < end && (**pp == 'e' || **pp == 'E')) {
            (*pp)++;
            if (*pp < end && (**pp == '+' || **pp == '-')) (*pp)++;
            while (*pp < end && **pp >= '0' && **pp <= '9') (*pp)++;
        }
        return v_num(neg ? -v : v);
    }
}

static void json_str_buf(JsVal v, char *out, int max, int *len, int depth);

static void json_put(char *out, int max, int *len, const char *s, int n)
{
    for (int i = 0; i < n && *len < max - 1; i++) out[(*len)++] = s[i];
}

static void json_put_str(JsVal s, char *out, int max, int *len)
{
    json_put(out, max, len, "\"", 1);
    if (s.t == JV_STR && s.u.s) {
        for (int i = 0; i < s.u.s->len && *len < max - 3; i++) {
            char c = s.u.s->s[i];
            if (c == '"' || c == '\\') { json_put(out, max, len, "\\", 1); json_put(out, max, len, &c, 1); }
            else if (c == '\n') json_put(out, max, len, "\\n", 2);
            else if (c == '\r') json_put(out, max, len, "\\r", 2);
            else if (c == '\t') json_put(out, max, len, "\\t", 2);
            else json_put(out, max, len, &c, 1);
        }
    }
    json_put(out, max, len, "\"", 1);
}

static void json_str_buf(JsVal v, char *out, int max, int *len, int depth)
{
    if (*len >= max - 2 || depth > 32) return;
    if (v.t == JV_UNDEF) { json_put(out, max, len, "null", 4); return; }
    if (v.t == JV_NULL) { json_put(out, max, len, "null", 4); return; }
    if (v.t == JV_BOOL) { if (v.u.b) json_put(out, max, len, "true", 4); else json_put(out, max, len, "false", 5); return; }
    if (v.t == JV_NUM) { char b[32]; i64_text(v.u.n, b); json_put(out, max, len, b, (int)strlen(b)); return; }
    if (v.t == JV_STR) { json_put_str(v, out, max, len); return; }
    if (v.t != JV_OBJ || !v.u.o) { json_put(out, max, len, "null", 4); return; }
    JsObj *o = v.u.o;
    if (o->kind == KJ_ARRAY) {
        json_put(out, max, len, "[", 1);
        for (int i = 0; i < o->arr_len; i++) {
            if (i) json_put(out, max, len, ",", 1);
            json_str_buf(get_index(v, i), out, max, len, depth + 1);
        }
        json_put(out, max, len, "]", 1);
        return;
    }
    if (o->kind == KJ_FUNC || o->kind == KJ_NATIVE || o->kind == KJ_NATIVE2) {
        json_put(out, max, len, "null", 4);
        return;
    }
    json_put(out, max, len, "{", 1);
    int first = 1;
    for (JsProp *p = o->props; p; p = p->next) {
        if (p->flags & 2) continue;
        if (p->name[0] == '_' && p->name[1] == '_') continue;
        if (p->val.t == JV_UNDEF) continue;
        if ((p->val.t == JV_OBJ && p->val.u.o &&
             (p->val.u.o->kind == KJ_FUNC || p->val.u.o->kind == KJ_NATIVE ||
              p->val.u.o->kind == KJ_NATIVE2))) continue;
        if (!first) json_put(out, max, len, ",", 1);
        first = 0;
        json_put_str(v_str(p->name), out, max, len);
        json_put(out, max, len, ":", 1);
        json_str_buf(p->val, out, max, len, depth + 1);
    }
    json_put(out, max, len, "}", 1);
}

static JsVal n_object_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    const char *name = fn_name(self);
    if (strcmp(name, "hasOwnProperty") == 0) {
        if (thisv.t != JV_OBJ || !thisv.u.o) return v_bool(0);
        JsVal ks = to_strv(arg(args, argc, 0));
        if (ks.t != JV_STR || !ks.u.s) return v_bool(0);
        JsProp *p = find_prop(thisv.u.o, ks.u.s->s);
        return v_bool(p && !(p->flags & 2));
    }
    if (strcmp(name, "toString") == 0) {
        if (thisv.t == JV_OBJ && thisv.u.o && thisv.u.o->kind == KJ_ARRAY) return to_strv(thisv);
        if (thisv.t == JV_OBJ && thisv.u.o && thisv.u.o->kind == KJ_ERROR) return to_strv(thisv);
        return v_str("[object Object]");
    }
    if (strcmp(name, "valueOf") == 0) return thisv;
    return v_undef();
}

static JsVal n_static_method(JsObj *self, JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    const char *name = fn_name(self);
    JsObj *target = self->proto ? self->proto : 0;
    /* constructor name stored in "ctor" prop on namespace */
    JsVal cv = raw_get(self, "__ctor");
    const char *ctor = (cv.t == JV_STR && cv.u.s) ? cv.u.s->s : "";

    /* JSON */
    if (strcmp(ctor, "JSON") == 0) {
        if (strcmp(name, "parse") == 0) {
            JsVal sv = str_val(arg(args, argc, 0));
            const char *p = sv.u.s ? sv.u.s->s : "";
            const char *end = p + (sv.u.s ? sv.u.s->len : 0);
            return json_parse_val(&p, end);
        }
        if (strcmp(name, "stringify") == 0) {
            static char jbuf[32768];
            int len = 0;
            json_str_buf(arg(args, argc, 0), jbuf, sizeof(jbuf), &len, 0);
            jbuf[len] = 0;
            return v_str_len(jbuf, len);
        }
    }
    /* Math */
    if (strcmp(ctor, "Math") == 0) {
        i64 a = to_num(arg(args, argc, 0));
        if (strcmp(name, "abs") == 0) return v_num(a < 0 ? -a : a);
        if (strcmp(name, "floor") == 0 || strcmp(name, "ceil") == 0 || strcmp(name, "trunc") == 0) return v_num(a);
        if (strcmp(name, "round") == 0) return v_num(a);
        if (strcmp(name, "sqrt") == 0) {
            if (a <= 0) return v_num(0);
            i64 x = a, y = (x + 1) / 2;
            while (y < x) { x = y; y = (x + a / x) / 2; }
            return v_num(x);
        }
        if (strcmp(name, "pow") == 0) return v_num(js_pow(a, to_num(arg(args, argc, 1))));
        if (strcmp(name, "max") == 0) {
            i64 m = argc ? to_num(arg(args, argc, 0)) : 0;
            for (int i = 1; i < argc; i++) { i64 v = to_num(arg(args, argc, i)); if (v > m) m = v; }
            return v_num(m);
        }
        if (strcmp(name, "min") == 0) {
            i64 m = argc ? to_num(arg(args, argc, 0)) : 0;
            for (int i = 1; i < argc; i++) { i64 v = to_num(arg(args, argc, i)); if (v < m) m = v; }
            return v_num(m);
        }
        if (strcmp(name, "random") == 0) {
            static u32 seed = 2463534242u;
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            return v_num((i64)(seed & 0x7FFFFFFF));
        }
        if (strcmp(name, "sign") == 0) return v_num(a > 0 ? 1 : (a < 0 ? -1 : 0));
        if (strcmp(name, "imul") == 0) return v_num(to_int32(a * to_num(arg(args, argc, 1))));
        if (strcmp(name, "clz32") == 0) {
            u32 x = (u32)to_int32(a); int n = 32;
            while (x) { n--; x >>= 1; }
            return v_num(n);
        }
        if (strcmp(name, "log") == 0) return v_num(a > 0 ? 1 : 0);
        if (strcmp(name, "sin") == 0 || strcmp(name, "cos") == 0 || strcmp(name, "tan") == 0) return v_num(0);
        return v_num(0);
    }
    /* Array static */
    if (strcmp(ctor, "Array") == 0) {
        if (strcmp(name, "isArray") == 0) {
            JsVal v = arg(args, argc, 0);
            return v_bool(v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_ARRAY);
        }
        if (strcmp(name, "from") == 0) {
            JsVal src = arg(args, argc, 0);
            JsVal out = make_array();
            if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY)
                for (int i = 0; i < src.u.o->arr_len; i++) array_push_val(out.u.o, get_index(src, i));
            else if (src.t == JV_STR && src.u.s)
                for (int i = 0; i < src.u.s->len; i++) array_push_val(out.u.o, v_str_len(src.u.s->s + i, 1));
            else if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_SET) {
                JsVal items = raw_get(src.u.o, "__items");
                if (items.t == JV_OBJ && items.u.o)
                    for (int i = 0; i < items.u.o->arr_len; i++) array_push_val(out.u.o, get_index(items, i));
            }
            if (argc > 1 && is_callable(arg(args, argc, 1))) {
                JsVal cb = arg(args, argc, 1);
                for (int i = 0; i < out.u.o->arr_len; i++) {
                    JsVal av[2]; av[0] = get_index(out, i); av[1] = v_num(i);
                    JsVal r = call_value(cb, v_undef(), av, 2);
                    if (js_exc) return out;
                    out.u.o->arr[i] = r;
                }
            }
            return out;
        }
        if (strcmp(name, "of") == 0) return make_array_vals(args, argc);
    }
    /* Object static */
    if (strcmp(ctor, "Object") == 0) {
        if (strcmp(name, "keys") == 0) {
            JsVal out = make_array();
            JsVal o = arg(args, argc, 0);
            if (o.t == JV_OBJ && o.u.o) {
                if (o.u.o->kind == KJ_ARRAY)
                    for (int i = 0; i < o.u.o->arr_len; i++) {
                        char kb[24]; i64_text(i, kb);
                        array_push_val(out.u.o, v_str(kb));
                    }
                for (JsProp *p = o.u.o->props; p; p = p->next)
                    if (!(p->flags & 2) && !(p->name[0] == '_' && p->name[1] == '_'))
                        array_push_val(out.u.o, v_str(p->name));
            }
            return out;
        }
        if (strcmp(name, "values") == 0) {
            JsVal out = make_array();
            JsVal o = arg(args, argc, 0);
            if (o.t == JV_OBJ && o.u.o) {
                if (o.u.o->kind == KJ_ARRAY)
                    for (int i = 0; i < o.u.o->arr_len; i++) array_push_val(out.u.o, get_index(o, i));
                for (JsProp *p = o.u.o->props; p; p = p->next)
                    if (!(p->flags & 2) && !(p->name[0] == '_' && p->name[1] == '_'))
                        array_push_val(out.u.o, p->val);
            }
            return out;
        }
        if (strcmp(name, "entries") == 0) {
            JsVal out = make_array();
            JsVal o = arg(args, argc, 0);
            if (o.t == JV_OBJ && o.u.o) {
                for (JsProp *p = o.u.o->props; p; p = p->next) {
                    if ((p->flags & 2) || (p->name[0] == '_' && p->name[1] == '_')) continue;
                    JsVal pair = make_array();
                    array_push_val(pair.u.o, v_str(p->name));
                    array_push_val(pair.u.o, p->val);
                    array_push_val(out.u.o, pair);
                }
            }
            return out;
        }
        if (strcmp(name, "assign") == 0) {
            JsVal dst = arg(args, argc, 0);
            if (dst.t != JV_OBJ || !dst.u.o) return dst;
            for (int i = 1; i < argc; i++) {
                JsVal src = arg(args, argc, i);
                if (src.t != JV_OBJ || !src.u.o) continue;
                for (JsProp *p = src.u.o->props; p; p = p->next)
                    if (!(p->flags & 2)) raw_set(dst.u.o, p->name, p->val);
                if (src.u.o->kind == KJ_ARRAY)
                    for (int k = 0; k < src.u.o->arr_len; k++) {
                        char kb[24]; i64_text(k, kb);
                        raw_set(dst.u.o, kb, get_index(src, k));
                    }
            }
            return dst;
        }
        if (strcmp(name, "create") == 0) {
            JsObj *o = mk_obj(KJ_PLAIN);
            JsVal pr = arg(args, argc, 0);
            if (pr.t == JV_OBJ && pr.u.o) o->proto = pr.u.o;
            return v_obj(o);
        }
        if (strcmp(name, "freeze") == 0 || strcmp(name, "preventExtensions") == 0 ||
            strcmp(name, "seal") == 0)
            return arg(args, argc, 0);
        if (strcmp(name, "isFrozen") == 0 || strcmp(name, "isSealed") == 0)
            return v_bool(1);
        if (strcmp(name, "fromEntries") == 0) {
            JsObj *o = mk_obj(KJ_PLAIN);
            JsVal src = arg(args, argc, 0);
            if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY)
                for (int i = 0; i < src.u.o->arr_len; i++) {
                    JsVal pair = get_index(src, i);
                    JsVal k = get_index(pair, 0);
                    if (k.t == JV_STR && k.u.s) raw_set(o, k.u.s->s, get_index(pair, 1));
                }
            return v_obj(o);
        }
        if (strcmp(name, "getOwnPropertyNames") == 0) return n_static_method(self, v_undef(), args, argc);
    }
    /* Promise static */
    if (strcmp(ctor, "Promise") == 0) {
        if (strcmp(name, "resolve") == 0) {
            JsVal v = arg(args, argc, 0);
            if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_PROMISE) return v;
            JsVal pr = promise_new();
            resolve_promise_val(pr, v);
            return pr;
        }
        if (strcmp(name, "reject") == 0) {
            JsVal pr = promise_new();
            reject_promise_val(pr, arg(args, argc, 0));
            return pr;
        }
        if (strcmp(name, "all") == 0) {
            JsVal out = make_array();
            JsVal src = arg(args, argc, 0);
            if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY)
                for (int i = 0; i < src.u.o->arr_len; i++) array_push_val(out.u.o, get_index(src, i));
            JsVal pr = promise_new();
            resolve_promise_val(pr, out);
            return pr;
        }
        if (strcmp(name, "race") == 0) {
            JsVal src = arg(args, argc, 0);
            JsVal pr = promise_new();
            if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY && src.u.o->arr_len)
                resolve_promise_val(pr, get_index(src, 0));
            return pr;
        }
    }
    /* Number / String / Date / RegExp */
    if (strcmp(ctor, "Number") == 0) {
        if (strcmp(name, "isNaN") == 0) return v_bool(0);
        if (strcmp(name, "isFinite") == 0) return v_bool(1);
        if (strcmp(name, "isInteger") == 0) return v_bool(arg(args, argc, 0).t == JV_NUM);
        if (strcmp(name, "parseInt") == 0) return v_num(to_num(arg(args, argc, 0)));
        if (strcmp(name, "parseFloat") == 0) return v_num(to_num(arg(args, argc, 0)));
    }
    if (strcmp(ctor, "String") == 0) {
        if (strcmp(name, "fromCharCode") == 0) {
            char buf[256]; int n = 0;
            for (int i = 0; i < argc && n < 250; i++) buf[n++] = (char)to_num(arg(args, argc, i));
            buf[n] = 0;
            return v_str_len(buf, n);
        }
    }
    if (strcmp(ctor, "Date") == 0) {
        if (strcmp(name, "now") == 0) return v_num((i64)timer_ms());
    }
    if (strcmp(ctor, "performance") == 0) {
        if (strcmp(name, "now") == 0) return v_num((i64)timer_ms());
    }
    (void)target;
    return v_undef();
}

static JsVal n_error_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsObj *o = mk_obj(KJ_ERROR);
    if (!o) return v_null();
    raw_set(o, "name", arg(args, argc, 0).t == JV_STR ? arg(args, argc, 0) : v_str("Error"));
    raw_set(o, "message", v_str(""));
    return v_obj(o);
}

static JsVal n_named_error(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsObj *o = mk_obj(KJ_ERROR);
    if (!o) return v_null();
    raw_set(o, "name", v_str("Error"));
    raw_set(o, "message", to_strv(arg(args, argc, 0)));
    return v_obj(o);
}

static JsVal n_builtin_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    return v_undef();
}

static JsVal n_log(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    for (int i = 0; i < argc; i++) {
        JsVal s = to_strv(args[i]);
        if (s.t == JV_STR && s.u.s)
            serial_write(s.u.s->s);
        if (i + 1 < argc) serial_write(" ");
    }
    serial_write("\n");
    return v_undef();
}

/* ---- timers / host -------------------------------------------------------- */
#define JS_TIMER_MAX 16
typedef struct {
    int used, id, repeating;
    u64 at;
    u32 every;
    JsVal fn, arg;
} JsTimer2;
static JsTimer2 jt[16];
static int jt_next = 1;
static u64 jt_now;

static JsVal schedule_timer(JsVal *args, int argc, int repeat)
{
    int slot = -1;
    for (int i = 0; i < JS_TIMER_MAX; i++) if (!jt[i].used) { slot = i; break; }
    if (slot < 0) return v_num(0);
    int delay = (int)to_num(arg(args, argc, 1));
    if (delay < 0) delay = 0;
    jt[slot].used = 1;
    jt[slot].id = jt_next++;
    jt[slot].repeating = repeat;
    jt[slot].every = (u32)delay;
    jt[slot].at = timer_ms() + (u64)delay;
    jt[slot].fn = arg(args, argc, 0);
    jt[slot].arg = arg(args, argc, 2);
    return v_num(jt[slot].id);
}

static JsVal n_set_timeout(JsVal t, JsVal *a, int c) { (void)t; return schedule_timer(a, c, 0); }
static JsVal n_set_interval(JsVal t, JsVal *a, int c) { (void)t; return schedule_timer(a, c, 1); }
static JsVal n_clear_timer(JsVal t, JsVal *a, int c)
{
    (void)t;
    int id = (int)to_num(arg(a, c, 0));
    for (int i = 0; i < JS_TIMER_MAX; i++)
        if (jt[i].used && jt[i].id == id) jt[i].used = 0;
    return v_undef();
}

static JsVal n_queue_microtask(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal fn = arg(a, c, 0);
    JsJob *j = (JsJob *)js_alloc(sizeof(JsJob));
    if (j) { j->kind = 2; j->fn = fn; j->thisv = v_undef(); j->arg = v_undef(); job_push(j); }
    return v_undef();
}

/* ---- fetch ---------------------------------------------------------------- */
static int js_host_http(const char *method, const char *url,
                        const char *headers, const char *body,
                        char *out, int max, int *status_out);
static JsVal n_response_text(JsVal thisv, JsVal *args, int argc);
static JsVal n_null_method(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_null();
}
static JsVal n_response_json(JsVal thisv, JsVal *args, int argc);
static void js_resolve_url(const char *href, char *out, int max);

/* ---- fetch ---------------------------------------------------------------- */
static JsVal n_fetch(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal uv = arg(args, argc, 0);
    const char *method = "GET";
    char hdrbuf[768]; hdrbuf[0] = 0;
    const char *body = 0;
    /* fetch(Request-like object) support */
    if (uv.t == JV_OBJ && uv.u.o && uv.u.o->kind == KJ_PLAIN) {
        JsVal u2 = raw_get(uv.u.o, "url");
        if (u2.t == JV_STR) uv = u2;
        JsVal m2 = raw_get(uv.u.o, "method");
        if (m2.t == JV_STR && m2.u.s) method = m2.u.s->s;
    }
    if (argc > 1 && arg(args, argc, 1).t == JV_OBJ && arg(args, argc, 1).u.o) {
        JsObj *init = arg(args, argc, 1).u.o;
        JsVal m = raw_get(init, "method");
        if (m.t == JV_STR && m.u.s) method = m.u.s->s;
        JsVal hs = raw_get(init, "headers");
        int hn = 0;
        if (hs.t == JV_OBJ && hs.u.o) {
            for (JsProp *p = hs.u.o->props; p; p = p->next) {
                if (p->flags & 2) continue;
                if (p->name[0] == '_' && p->name[1] == '_') continue;
                for (int i = 0; p->name[i] && hn < 700; i++) hdrbuf[hn++] = p->name[i];
                if (hn < 700) hdrbuf[hn++] = ':';
                if (hn < 700) hdrbuf[hn++] = ' ';
                JsVal vv = to_strv(p->val);
                if (vv.t == JV_STR && vv.u.s)
                    for (int i = 0; i < vv.u.s->len && hn < 730; i++) hdrbuf[hn++] = vv.u.s->s[i];
                if (hn < 740) hdrbuf[hn++] = '\r';
                if (hn < 745) hdrbuf[hn++] = '\n';
            }
        }
        hdrbuf[hn] = 0;
        JsVal bv = raw_get(init, "body");
        if (bv.t == JV_STR && bv.u.s) {
            body = bv.u.s->s;
        } else if (bv.t == JV_OBJ && bv.u.o && bv.u.o->kind == KJ_PLAIN) {
            JsVal sv = raw_get(bv.u.o, "__text");
            if (sv.t == JV_STR && sv.u.s) body = sv.u.s->s;
        }
    }
    JsVal us = to_strv(uv);
    if (us.t != JV_STR || !us.u.s) return v_null();
    char full[384];
    js_resolve_url(us.u.s->s, full, sizeof(full));

    static char resp[131072];
    int status = 0;
    int ok = js_host_http(method, full, hdrbuf, body, resp, sizeof(resp), &status);
    JsObj *ro = mk_obj(KJ_PLAIN);
    if (!ro) return v_null();
    raw_set(ro, "ok", v_bool(ok && status >= 200 && status < 300));
    raw_set(ro, "status", v_num(ok ? status : 0));
    raw_set(ro, "statusText", v_str(ok ? (status < 400 ? "OK" : "Error") : "Network Error"));
    raw_set(ro, "url", v_str(full));
    raw_set(ro, "text_body", v_str(ok ? resp : ""));
    raw_set(ro, "text", mk_native("text", n_response_text));
    raw_set(ro, "json", mk_native("json", n_response_json));
    JsObj *hdrs = mk_obj(KJ_PLAIN);
    if (ro && hdrs) {
        raw_set(ro, "headers", v_obj(hdrs));
        raw_set(hdrs, "get", mk_native("get", n_null_method));
    }
    JsVal pr = promise_new();
    resolve_promise_val(pr, v_obj(ro));
    return pr;
}

static JsVal n_response_text(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    JsVal body = v_str("");
    if (thisv.t == JV_OBJ && thisv.u.o) body = raw_get(thisv.u.o, "text_body");
    JsVal pr = promise_new();
    resolve_promise_val(pr, to_strv(body));
    return pr;
}

static JsVal n_response_json(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    JsVal body = v_str("");
    if (thisv.t == JV_OBJ && thisv.u.o) body = raw_get(thisv.u.o, "text_body");
    JsVal pr = promise_new();
    JsVal sv = to_strv(body);
    const char *p = sv.u.s ? sv.u.s->s : "";
    const char *end = p + (sv.u.s ? sv.u.s->len : 0);
    JsVal parsed = json_parse_val(&p, end);
    resolve_promise_val(pr, parsed);
    return pr;
}

/* ---- location / cookies / reload ------------------------------------------- */
static int js_reload_pending;
int js_reload_requested(void) { return js_reload_pending; }
void js_clear_reload_request(void) { js_reload_pending = 0; }

static char js_cookie_jar[4096];
static char js_cookie_pair[256];
static void js_cookie_store(const char *name, const char *value)
{
    if (!name || !name[0]) return;
    int n = 0;
    if (value && value[0]) {
        for (int i = 0; name[i] && n < 60; i++) js_cookie_pair[n++] = name[i];
        if (n < 62) js_cookie_pair[n++] = '=';
        for (int i = 0; value[i] && n < 240; i++) js_cookie_pair[n++] = value[i];
    }
    js_cookie_pair[n] = 0;
    int out = 0;
    int nl = 0; while (name[nl] && nl < 60) nl++;
    const char *p = js_cookie_jar;
    int first = 1;
    while (*p) {
        const char *amp = p; while (*amp && *amp != ';') amp++;
        const char *eq = p; while (eq < amp && *eq != '=') eq++;
        if (!(eq - p == nl && memcmp(p, name, (size_t)nl) == 0)) {
            if (!first && out < 4090) js_cookie_jar[out++] = ';';
            first = 0;
            for (const char *q = p; q < amp && out < 4090; q++) js_cookie_jar[out++] = *q;
        }
        p = *amp ? amp + 1 : amp;
        while (*p == ' ') p++;
    }
    if (js_cookie_pair[0]) {
        if (!first && out < 4090) js_cookie_jar[out++] = ';';
        for (int i = 0; js_cookie_pair[i] && out < 4090; i++) js_cookie_jar[out++] = js_cookie_pair[i];
    }
    js_cookie_jar[out] = 0;
}

static JsVal n_location_reload(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    js_reload_pending = 1;
    return v_undef();
}
static JsVal n_location_assign(JsVal t, JsVal *a, int c)
{
    (void)t; (void)c;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t == JV_STR && s.u.s) {
        char full[384];
        js_resolve_url(s.u.s->s, full, sizeof(full));
        int n = 0; while (full[n] && n < (int)sizeof(js_page_url)-1) { js_page_url[n]=full[n]; n++; }
        js_page_url[n]=0;
        js_reload_pending = 2;
    }
    return v_undef();
}
static int has_prefix_ci_local(const char *s, const char *p)
{
    for (int i = 0; p[i]; i++) {
        char a = s[i], b = p[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static void js_resolve_url(const char *href, char *out, int max)
{
    if (!href || !max) { if (max) out[0] = 0; return; }
    int n = 0;
    if (has_prefix_ci_local(href, "http://") || has_prefix_ci_local(href, "https://")) {
        while (href[n] && n < max - 1) { out[n] = href[n]; n++; }
        out[n] = 0;
        return;
    }
    const char *base = js_page_url;
    /* Scheme plus authority of the current page. */
    int auth = -1;
    for (int i = 0; base[i]; i++) {
        if (base[i] == ':' && base[i+1] == '/' && base[i+2] == '/') {
            auth = i + 3;
            break;
        }
    }
    if (auth < 0) {
        while (href[n] && n < max - 1) { out[n] = href[n]; n++; }
        out[n] = 0;
        return;
    }
    char origin[192];
    int on = 0;
    for (int i = 0; i < auth && on < (int)sizeof(origin) - 1; i++) origin[on++] = base[i];
    int h = auth;
    while (base[h] && base[h] != '/' && base[h] != '?' && base[h] != '#' && on < (int)sizeof(origin) - 1)
        origin[on++] = base[h++];
    origin[on] = 0;

    if (href[0] == '/' && href[1] == '/') {
        /* protocol-relative: keep scheme, copy rest */
        int scheme_len = auth - 2;
        for (int i = 0; i < scheme_len && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
        out[n] = 0;
        return;
    }
    if (href[0] == '/') {
        for (int i = 0; i < on && n < max - 1; i++) out[n++] = origin[i];
        for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
        out[n] = 0;
        return;
    }
    /* Relative to the directory containing the current page. */
    int last_slash = -1;
    for (int i = auth; base[i]; i++) if (base[i] == '/') last_slash = i;
    if (last_slash >= 0) {
        for (int i = 0; i <= last_slash && n < max - 1; i++) out[n++] = base[i];
    } else {
        for (int i = 0; i < on && n < max - 1; i++) out[n++] = origin[i];
        if (n < max - 1) out[n++] = '/';
    }
    for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
    out[n] = 0;
}

/* External script + recaptcha widget handling hooks. */
static void js_fire_script_event(int node, const char *type);
static void js_eval_external(const char *src, int len);
static int js_grecaptcha_ready;

static void js_call_global(const char *name)
{
    JsBinding *b = globals ? env_lookup(globals, name) : 0;
    JsVal f = b ? b->val : v_undef();
    if ((f.t != JV_OBJ || !f.u.o) && dom_win_obj)
        f = raw_get(dom_win_obj, name);
    if (is_callable(f)) {
        call_value(f, dom_win_obj ? v_obj(dom_win_obj) : v_undef(), 0, 0);
        if (js_exc) { js_exc = 0; }
    }
}

static void js_after_append(int node)
{
    if (node <= 0 || html_dom_type(node) != 1) return;
    const char *tag = html_dom_tag(node);
    if (!tag || strcmp(tag, "script") != 0) return;
    char src[256];
    html_dom_get_attr(node, "src", src, sizeof(src));
    if (!src[0]) return;
    if (str_find(src, (int)strlen(src), "recaptcha/api.js", 16, 0) >= 0) {
        /* parse onload= / render= query */
        char onload[64]; onload[0] = 0;
        const char *q = src;
        while (*q && *q != '?') q++;
        if (*q == '?') q++;
        while (*q) {
            const char *k = q;
            while (*q && *q != '=' && *q != '&') q++;
            if (*q == '=') {
                const char *v = ++q;
                while (*q && *q != '&') q++;
                int kl = (int)((q - v));
                if ((int)((v - 1) - k) == 6 && memcmp(k, "onload", 6) == 0) {
                    int n = 0;
                    const char *vs = v;
                    /* v..q is value; but q at & or end */
                    int vl = 0; while (vs[vl] && vs[vl] != '&') vl++;
                    (void)kl;
                    for (int i = 0; i < vl && i < 63; i++) onload[n++] = vs[i];
                    onload[n] = 0;
                }
            }
            if (*q == '&') q++;
        }
        js_eval_external(recaptcha_js, (int)strlen(recaptcha_js));
        js_eval_external(recaptcha_js, (int)strlen(recaptcha_js));
        js_grecaptcha_ready = 1;
        if (onload[0]) js_call_global(onload);
        js_fire_script_event(node, "load");
    } else if (src[0]) {
        /* Fetch and evaluate other external scripts synchronously, then fire
           their load event like a normal browser. */
        char full[384];
        js_resolve_url(src, full, sizeof(full));
        static char ebuf[65536];
        int status = 0;
        ebuf[0] = 0;
        int ok = js_host_http("GET", full, 0, 0, ebuf, sizeof(ebuf), &status);
        if (ok && status >= 200 && status < 300 && ebuf[0])
            js_eval_external(ebuf, (int)strlen(ebuf));
        js_fire_script_event(node, "load");
    }
}

/* grecaptcha widget state */
static JsObj *grecaptcha_obj;
static JsVal grecaptcha_cb;
static int grecaptcha_widget_node;
static int grecaptcha_dark;
static JsVal grecaptcha_token;

static const char *grecaptcha_color(int dark, const char *d, const char *l)
{
    return dark ? d : l;
}

static void grecaptcha_set_check(int checked)
{
    if (grecaptcha_widget_node < 0) return;
    JsVal el = dom_mk_node(grecaptcha_widget_node);
    if (el.t != JV_OBJ || !el.u.o) return;
    JsVal fn = get_prop(el, "querySelector");
    if (!is_callable(fn)) return;
    JsVal av[1]; av[0] = v_str("#rc-check");
    JsVal chk = call_value(fn, el, av, 1);
    if (js_exc) js_exc = 0;
    if (chk.t == JV_OBJ && chk.u.o) {
        /* UTF-8 check mark, matching the green tick in Google's widget. */
        static const char tick[] = "\xE2\x9C\x93";
        set_prop(chk, "textContent", v_str(checked ? tick : ""));
        set_prop(chk, "ariaChecked", v_bool(checked));
        if (checked) {
            set_prop(chk, "style", v_str(grecaptcha_dark
                ? "display:inline-block;width:28px;height:28px;box-sizing:border-box;"
                  "border:2px solid #c1c1c1;border-radius:2px;background:#f9f9f9;"
                  "margin-right:12px;text-align:center;line-height:24px;font-size:20px;"
                  "font-weight:700;color:#0f9d58"
                : "display:inline-block;width:28px;height:28px;box-sizing:border-box;"
                  "border:2px solid #c1c1c1;border-radius:2px;background:#ffffff;"
                  "margin-right:12px;text-align:center;line-height:24px;font-size:20px;"
                  "font-weight:700;color:#0f9d58"));
        } else {
            set_prop(chk, "style", v_str(grecaptcha_dark
                ? "display:inline-block;width:28px;height:28px;box-sizing:border-box;"
                  "border:2px solid #c1c1c1;border-radius:2px;background:#f9f9f9;"
                  "margin-right:12px;text-align:center;line-height:24px;font-size:20px;"
                  "font-weight:700;color:#0f9d58"
                : "display:inline-block;width:28px;height:28px;box-sizing:border-box;"
                  "border:2px solid #c1c1c1;border-radius:2px;background:#f9f9f9;"
                  "margin-right:12px;text-align:center;line-height:24px;font-size:20px;"
                  "font-weight:700;color:#0f9d58"));
        }
    }
}

static JsVal n_grecaptcha_render(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal target = arg(args, argc, 0);
    int tnode = -1;
    if (target.t == JV_STR && target.u.s)
        tnode = html_dom_query(0, target.u.s ? target.u.s->s : "");
    else if (target.t == JV_OBJ && target.u.o && target.u.o->kind == KJ_ELEMENT)
        tnode = target.u.o->index;
    if (tnode < 0) {
        JsVal ts = target.t == JV_STR ? target : v_str("");
        /* try getElementById fallback */
        JsVal doc = globals ? env_get(globals, "document") : v_undef();
        if (doc.t == JV_OBJ && doc.u.o) {
            JsVal fn = get_prop(doc, "getElementById");
            JsVal av[1]; av[0] = ts;
            JsVal el = call_value(fn, doc, av, 1);
            if (js_exc) js_exc = 0;
            if (el.t == JV_OBJ && el.u.o && el.u.o->kind == KJ_ELEMENT) tnode = el.u.o->index;
        }
    }
    JsVal opts = arg(args, argc, 1);
    grecaptcha_token = v_undef();
    grecaptcha_cb = v_undef();
    grecaptcha_dark = 1;
    char sitekey[128];
    sitekey[0] = 0;
    if (opts.t == JV_OBJ && opts.u.o) {
        JsVal cb = raw_get(opts.u.o, "callback");
        if (is_callable(cb)) grecaptcha_cb = cb;
        JsVal th = raw_get(opts.u.o, "theme");
        if (th.t == JV_STR && th.u.s &&
            strcmp(th.u.s->s, "light") == 0)
            grecaptcha_dark = 0;
        JsVal sk = raw_get(opts.u.o, "sitekey");
        if (sk.t == JV_STR && sk.u.s) {
            int n = 0;
            while (sk.u.s->s[n] && n < (int)sizeof(sitekey) - 1) {
                sitekey[n] = sk.u.s->s[n];
                n++;
            }
            sitekey[n] = 0;
        }
    }
    if (tnode >= 0) {
        grecaptcha_widget_node = tnode;
        /* Build the Google reCAPTCHA v2 anchor box: 304x78, checkbox on
           the left, label, and the reCAPTCHA logo/footer on the right. */
        html_dom_clear_children(tnode);
        int box = html_dom_create(1, "div");
        if (box >= 0) {
            html_dom_set_attr(box, "id", "recaptcha-box");
            html_dom_set_attr(box, "class", "recaptcha-box");
            html_dom_set_attr(box, "role", "checkbox");
            html_dom_set_attr(box, "aria-checked", "false");
            html_dom_set_attr(box, "style", grecaptcha_dark
                ? "display:flex;align-items:center;justify-content:space-between;"
                  "width:304px;height:78px;background:#222222;border:1px solid #525252;"
                  "border-radius:3px;padding:0 10px 0 12px;box-sizing:border-box;"
                  "color:#ffffff;font-family:Roboto,Arial,sans-serif"
                : "display:flex;align-items:center;justify-content:space-between;"
                  "width:304px;height:78px;background:#f9f9f9;border:1px solid #d3d3d3;"
                  "border-radius:3px;padding:0 10px 0 12px;box-sizing:border-box;"
                  "color:#202124;font-family:Roboto,Arial,sans-serif");

            int left = html_dom_create(1, "div");
            if (left >= 0) {
                html_dom_set_attr(left, "style",
                    "display:flex;align-items:center;width:216px;height:56px");
                int cb = html_dom_create(1, "span");
                if (cb >= 0) {
                    html_dom_set_attr(cb, "id", "rc-check");
                    html_dom_set_attr(cb, "class", "recaptcha-checkbox");
                    html_dom_set_attr(cb, "style",
                        "display:inline-block;width:28px;height:28px;box-sizing:border-box;"
                        "border:2px solid #c1c1c1;border-radius:2px;background:#f9f9f9;"
                        "margin-right:12px;text-align:center;line-height:24px;"
                        "font-size:20px;font-weight:700;color:#0f9d58");
                    html_dom_set_text(cb, "", 0);
                    html_dom_append(left, cb);
                }
                int lab = html_dom_create(1, "span");
                if (lab >= 0) {
                    html_dom_set_attr(lab, "id", "recaptcha-label");
                    html_dom_set_attr(lab, "style", grecaptcha_dark
                        ? "color:#ffffff;font-size:14px;line-height:18px;font-weight:400"
                        : "color:#202124;font-size:14px;line-height:18px;font-weight:400");
                    const char *t = "I'm not a robot";
                    html_dom_set_text(lab, t, (int)strlen(t));
                    html_dom_append(left, lab);
                }
                html_dom_append(box, left);
            }

            int brand = html_dom_create(1, "div");
            if (brand >= 0) {
                html_dom_set_attr(brand, "style",
                    "display:flex;flex-direction:column;align-items:center;"
                    "justify-content:center;width:52px;height:56px");
                int logo = html_dom_create(1, "span");
                if (logo >= 0) {
                    html_dom_set_attr(logo, "id", "recaptcha-logo");
                    html_dom_set_attr(logo, "style", grecaptcha_dark
                        ? "color:#c7cdd2;font-size:9px;line-height:12px;font-weight:700"
                        : "color:#5f6368;font-size:9px;line-height:12px;font-weight:700");
                    const char *t = "reCAPTCHA";
                    html_dom_set_text(logo, t, (int)strlen(t));
                    html_dom_append(brand, logo);
                }
                int terms = html_dom_create(1, "span");
                if (terms >= 0) {
                    html_dom_set_attr(terms, "id", "recaptcha-terms");
                    html_dom_set_attr(terms, "style", grecaptcha_dark
                        ? "color:#9aa0a6;font-size:7px;line-height:10px;font-weight:400"
                        : "color:#70757a;font-size:7px;line-height:10px;font-weight:400");
                    const char *t = "Privacy - Terms";
                    html_dom_set_text(terms, t, (int)strlen(t));
                    html_dom_append(brand, terms);
                }
                html_dom_append(box, brand);
            }
            html_dom_append(tnode, box);
        }
    }
    return v_num(0);
}

static JsVal n_grecaptcha_reset(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    grecaptcha_token = v_undef();
    grecaptcha_set_check(0);
    return v_undef();
}

static JsVal n_url_tostring(JsVal thisv, JsVal *a, int c);
static JsVal n_sp_get(JsVal thisv, JsVal *a, int c);
static JsVal n_sp_set(JsVal thisv, JsVal *a, int c);
static JsVal n_sp_has(JsVal thisv, JsVal *a, int c);
static JsVal n_sp_delete(JsVal thisv, JsVal *a, int c);
static JsVal n_sp_tostring(JsVal thisv, JsVal *a, int c);
static JsVal n_searchparams_ctor(JsVal t, JsVal *a, int c);
static JsVal n_encoder_encode(JsVal t, JsVal *a, int c);
static JsVal n_decoder_decode(JsVal t, JsVal *a, int c);
static JsVal n_grecaptcha_readyfn(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal fn = arg(a, c, 0);
    if (is_callable(fn)) { call_value(fn, v_undef(), 0, 0); if (js_exc) js_exc = 0; }
    return v_undef();
}

/* Stage 1: no native token callback; JS handles verification. */
static void js_recaptcha_verified(void)
{
    (void)0;
}

static JsVal n_grecaptcha_execute(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    if (grecaptcha_token.t == JV_STR) {
        if (is_callable(grecaptcha_cb)) {
            JsVal tok = grecaptcha_token;
            call_value(grecaptcha_cb, v_undef(), &tok, 1);
            if (js_exc) js_exc = 0;
        }
        return v_undef();
    }
    /* JS stage 1: challenge flow is handled by the browser-side script. */
    return v_undef();
}

static JsVal n_grecaptcha_getresponse(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return grecaptcha_token.t == JV_STR ? grecaptcha_token : v_str("");
}

/* User click on the widget: start the native anchor/reload/payload flow.
   The page callback fires only after a genuine userverify token arrives. */
static void js_recaptcha_click(void)
{
    if (grecaptcha_widget_node < 0) return;
    grecaptcha_token = v_undef();
    grecaptcha_set_check(0);
    /* Hand off to the browser-side JS implementation's flow. */
    js_call_global("__rc_begin");
}

/* ------------------------------------------------------------------------- */
/*  Global installation                                                      */
/* ------------------------------------------------------------------------- */
static void add_methods(JsObj *proto, const char *const *names)
{
    if (!proto) return;
    for (int i = 0; names[i]; i++)
        raw_set(proto, names[i], mk_method(names[i]));
}

static JsObj *make_static_ns(const char *ctor, const char *const *names)
{
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return 0;
    o->proto = 0;
    raw_set(o, "__ctor", v_str(ctor));
    for (int i = 0; names[i]; i++) {
        JsObj *f = mk_obj(KJ_NATIVE2);
        if (!f) continue;
        f->native2 = n_static_method;
        raw_set(f, "name", v_str(names[i]));
        raw_set(f, "__ctor", v_str(ctor));
        raw_set(o, names[i], v_obj(f));
    }
    return o;
}

static JsVal v_undef_dummy_never(void) { return v_undef(); }


/* ---- extra constructors and helpers --------------------------------------- */
static JsVal n_encoder_encode(JsVal t, JsVal *a, int c);
static JsVal n_decoder_decode(JsVal t, JsVal *a, int c);
static JsVal n_map_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsObj *o = mk_obj(KJ_MAP);
    if (!o) return v_null();
    JsVal items = make_array();
    raw_set(o, "__items", items);
    JsVal src = arg(args, argc, 0);
    if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY && src.u.o->arr_len > 0) {
        JsObj *arr = src.u.o;
        for (int i = 0; i < arr->arr_len; i++) {
            JsVal pair = get_index(src, i);
            if (pair.t == JV_OBJ && pair.u.o && pair.u.o->kind == KJ_ARRAY && pair.u.o->arr_len >= 2) {
                array_push_val(items.u.o, get_index(pair, 0));
                array_push_val(items.u.o, get_index(pair, 1));
            }
        }
    }
    return v_obj(o);
}

static JsVal n_set_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsObj *o = mk_obj(KJ_SET);
    if (!o) return v_null();
    JsVal items = make_array();
    raw_set(o, "__items", items);
    JsVal src = arg(args, argc, 0);
    if (src.t == JV_OBJ && src.u.o && src.u.o->kind == KJ_ARRAY)
        for (int i = 0; i < src.u.o->arr_len; i++) array_push_val(items.u.o, get_index(src, i));
    return v_obj(o);
}

static JsVal n_regexp_ctor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsObj *o = mk_obj(KJ_REGEXP);
    if (!o) return v_null();
    JsVal p = arg(args, argc, 0);
    if (p.t == JV_OBJ && p.u.o && p.u.o->kind == KJ_REGEXP) {
        o->prim = p.u.o->prim;
        o->prim2 = p.u.o->prim2;
        return v_obj(o);
    }
    o->prim = to_strv(p);
    JsVal f = arg(args, argc, 1);
    o->prim2 = f.t == JV_UNDEF ? v_str("") : to_strv(f);
    return v_obj(o);
}

static JsVal n_parse_int(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    return v_num(s.t == JV_STR && s.u.s ? parse_int_str(s.u.s->s, s.u.s->len) : 0);
}
static JsVal n_is_nan(JsVal t, JsVal *a, int c) { (void)t; (void)a; (void)c; return v_bool(0); }
static JsVal n_is_finite(JsVal t, JsVal *a, int c) { (void)t; (void)a; (void)c; return v_bool(1); }

static JsVal n_encode_component(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t != JV_STR || !s.u.s) return v_str("");
    const char *hex = "0123456789ABCDEF";
    int len = s.u.s->len;
    char *buf = (char *)js_alloc((u32)len * 3 + 1);
    if (!buf) return v_str("");
    int n = 0;
    for (int i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)s.u.s->s[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '!') {
            buf[n++] = (char)ch;
        } else if (ch == ' ') {
            buf[n++] = '%'; buf[n++] = '2'; buf[n++] = '0';
        } else {
            buf[n++] = '%'; buf[n++] = hex[ch >> 4]; buf[n++] = hex[ch & 15];
        }
    }
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal n_decode_component(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t != JV_STR || !s.u.s) return v_str("");
    int len = s.u.s->len;
    char *buf = (char *)js_alloc((u32)len + 1);
    if (!buf) return v_str("");
    int n = 0;
    for (int i = 0; i < len; i++) {
        if (s.u.s->s[i] == '%' && i + 2 < len) {
            int h = hexval(s.u.s->s[i+1]), l = hexval(s.u.s->s[i+2]);
            if (h >= 0 && l >= 0) { buf[n++] = (char)(h * 16 + l); i += 2; continue; }
        }
        buf[n++] = s.u.s->s[i];
    }
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal n_atob(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t != JV_STR || !s.u.s) return v_str("");
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *buf = (char *)js_alloc((u32)s.u.s->len + 1);
    if (!buf) return v_str("");
    int n = 0, val = 0, bits = -8;
    for (int i = 0; i < s.u.s->len; i++) {
        char ch = s.u.s->s[i];
        if (ch == '=') break;
        int idx = -1;
        for (int k = 0; k < 64; k++) if (tbl[k] == ch) { idx = k; break; }
        if (idx < 0) continue;
        val = (val << 6) | idx;
        bits += 6;
        if (bits >= 0) { buf[n++] = (char)((val >> bits) & 0xFF); bits -= 8; }
    }
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal n_btoa(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t != JV_STR || !s.u.s) return v_str("");
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int len = s.u.s->len;
    char *buf = (char *)js_alloc((u32)((len + 2) / 3) * 4 + 1);
    if (!buf) return v_str("");
    int n = 0;
    for (int i = 0; i < len; i += 3) {
        unsigned v = ((unsigned char)s.u.s->s[i]) << 16;
        if (i + 1 < len) v |= ((unsigned char)s.u.s->s[i+1]) << 8;
        if (i + 2 < len) v |= (unsigned char)s.u.s->s[i+2];
        buf[n++] = tbl[(v >> 18) & 63];
        buf[n++] = tbl[(v >> 12) & 63];
        buf[n++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        buf[n++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal n_url_ctor(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal us = to_strv(arg(a, c, 0));
    const char *u = us.t == JV_STR && us.u.s ? us.u.s->s : "";
    JsObj *o = mk_obj(KJ_PLAIN);
    raw_set(o, "href", v_str(u));
    /* origin */
    char origin[192]; int n = 0;
    int i = 0;
    while (u[i] && u[i] != '/' && n < 180) origin[n++] = u[i], i++;
    if (u[i] == '/' && u[i+1] == '/') {
        while (u[i] && u[i] != '/' && n < 180) origin[n++] = u[i], i++;
        /* skip host */
        while (u[i] && u[i] != '/' && n < 180) { origin[n++] = u[i]; i++; }
        origin[n] = 0;
    } else {
        while (i < 3 && n < 180) origin[n++] = u[i++];
        i = 0; while (u[i] && u[i] != '/' && n < 180) origin[n++] = u[i++];
        origin[n] = 0;
    }
    raw_set(o, "origin", v_str(origin));
    const char *q = u; while (*q && *q != '?' && *q != '#') q++;
    if (*q == '?') {
        const char *e = q; while (*e && *e != '#') e++;
        raw_set(o, "search", v_str_len(q, (int)(e - q)));
    } else raw_set(o, "search", v_str(""));
    JsObj *sp = mk_obj(KJ_PLAIN);
    JsVal spc = n_searchparams_ctor(v_undef(), a, 1);
    if (spc.t == JV_OBJ) sp = spc.u.o;
    raw_set(o, "searchParams", v_obj(sp));
    raw_set(o, "toString", mk_native("toString", n_url_tostring));
    raw_set(o, "hash", v_str(""));
    raw_set(o, "pathname", v_str("/"));
    return v_obj(o);
}

static JsVal n_url_tostring(JsVal thisv, JsVal *a, int c)
{
    (void)a; (void)c;
    if (thisv.t == JV_OBJ && thisv.u.o) return raw_get(thisv.u.o, "href");
    return v_str("");
}

static JsVal n_searchparams_ctor(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsObj *o = mk_obj(KJ_PLAIN);
    JsVal init = arg(a, c, 0);
    if (init.t == JV_STR && init.u.s) {
        const char *s = init.u.s->s;
        if (*s == '?') s++;
        const char *p = s;
        while (*p) {
            const char *amp = p; while (*amp && *amp != '&') amp++;
            const char *eq = p; while (eq < amp && *eq != '=') eq++;
            if (eq > p) {
                char name[128]; int nl = (int)(eq - p); if (nl > 127) nl = 127;
                for (int i = 0; i < nl; i++) name[i] = p[i];
                name[nl] = 0;
                char val[256]; int vl = (int)(amp - eq); if (eq < amp) vl--; else vl = 0;
                if (vl < 0) vl = 0; if (vl > 255) vl = 255;
                for (int i = 0; i < vl; i++) val[i] = eq[1 + i];
                val[vl] = 0;
                raw_set(o, name, v_str(val));
            }
            p = *amp ? amp + 1 : amp;
        }
    }
    raw_set(o, "get", mk_native("get", n_sp_get));
    raw_set(o, "set", mk_native("set", n_sp_set));
    raw_set(o, "append", mk_native("append", n_sp_set));
    raw_set(o, "has", mk_native("has", n_sp_has));
    raw_set(o, "delete", mk_native("delete", n_sp_delete));
    raw_set(o, "toString", mk_native("toString", n_sp_tostring));
    return v_obj(o);
}

static JsVal n_sp_get(JsVal thisv, JsVal *a, int c)
{
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_null();
    JsVal k = to_strv(arg(a, c, 0));
    if (k.t != JV_STR || !k.u.s) return v_null();
    JsVal v = raw_get(thisv.u.o, k.u.s->s);
    if (v.t == JV_UNDEF) return v_null();
    return v;
}

static JsVal n_sp_set(JsVal thisv, JsVal *a, int c)
{
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_undef();
    JsVal k = to_strv(arg(a, c, 0));
    JsVal v = to_strv(arg(a, c, 1));
    if (k.t == JV_STR && k.u.s)
        raw_set(thisv.u.o, k.u.s->s, v);
    return v_undef();
}

static JsVal n_sp_has(JsVal thisv, JsVal *a, int c)
{
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_bool(0);
    JsVal k = to_strv(arg(a, c, 0));
    if (k.t != JV_STR || !k.u.s) return v_bool(0);
    JsVal v = raw_get(thisv.u.o, k.u.s->s);
    return v_bool(v.t != JV_UNDEF);
}

static JsVal n_sp_delete(JsVal thisv, JsVal *a, int c)
{
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_undef();
    JsVal k = to_strv(arg(a, c, 0));
    if (k.t == JV_STR && k.u.s)
        raw_set(thisv.u.o, k.u.s->s, v_undef());
    return v_undef();
}

static JsVal n_sp_tostring(JsVal thisv, JsVal *a, int c)
{
    (void)a; (void)c;
    if (thisv.t != JV_OBJ || !thisv.u.o) return v_str("");
    char buf[1024]; int n = 0; int first = 1;
    for (JsProp *p = thisv.u.o->props; p; p = p->next) {
        if (p->name[0] == '_' || p->val.t == JV_OBJ) continue;
        if (!first && n < 1020) buf[n++] = '&';
        first = 0;
        for (int i = 0; p->name[i] && n < 1020; i++) buf[n++] = p->name[i];
        if (n < 1020) buf[n++] = '=';
        JsVal vs = to_strv(p->val);
        if (vs.t == JV_STR && vs.u.s)
            for (int i = 0; i < vs.u.s->len && n < 1020; i++) buf[n++] = vs.u.s->s[i];
    }
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsVal n_encoder_ctor(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    JsObj *o = mk_obj(KJ_PLAIN);
    raw_set(o, "encode", mk_native("encode", n_encoder_encode));
    raw_set(o, "decode", mk_native("decode", n_decoder_decode));
    return v_obj(o);
}
static JsVal n_encoder_encode(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    JsVal out = make_array();
    if (s.t == JV_STR && s.u.s)
        for (int i = 0; i < s.u.s->len; i++) array_push_val(out.u.o, v_num((unsigned char)s.u.s->s[i]));
    return out;
}
static JsVal n_decoder_decode(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal v = arg(a, c, 0);
    char buf[1024]; int n = 0;
    if (v.t == JV_OBJ && v.u.o && v.u.o->kind == KJ_ARRAY)
        for (int i = 0; i < v.u.o->arr_len && n < 1023; i++) buf[n++] = (char)to_num(get_index(v, i));
    buf[n] = 0;
    return v_str_len(buf, n);
}

static JsObj *raf_obj;
static JsVal n_raf(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal fn = arg(a, c, 0);
    if (is_callable(fn)) {
        JsVal ts = v_num((i64)timer_ms());
        call_value(fn, v_undef(), &ts, 1);
        if (js_exc) js_exc = 0;
    }
    return v_num(1);
}

static JsVal n_noop(JsVal t, JsVal *a, int c) { (void)t;(void)a;(void)c; return v_undef(); }
static JsVal n_observer_ctor(JsVal t, JsVal *a, int c)
{
    (void)t;(void)a;(void)c;
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o) return v_null();
    raw_set(o, "observe", mk_native("observe", n_noop));
    raw_set(o, "disconnect", mk_native("disconnect", n_noop));
    raw_set(o, "unobserve", mk_native("unobserve", n_noop));
    raw_set(o, "takeRecords", mk_native("takeRecords", n_noop));
    return v_obj(o);
}
static JsVal n_html_element_ctor(JsVal t, JsVal *a, int c)
{
    (void)a; (void)c;
    if (t.t == JV_OBJ && t.u.o)
        return t;
    int node = html_dom_create(1, "div");
    if (node < 0)
        return v_null();
    return dom_mk_node(node);
}
#define CE_MAX 64
static char ce_name[CE_MAX][64];
static JsVal ce_ctor[CE_MAX];
static int ce_count;

static void custom_elements_upgrade(void)
{
    for (int i = 1; i < html_dom_count(); i++) {
        const char *tag = html_dom_tag(i);
        if (!tag || !tag[0]) continue;
        for (int r = 0; r < ce_count; r++) {
            if (strcmp(tag, ce_name[r]) == 0) {
                JsVal o = dom_mk_node(i);
                if (o.t == JV_OBJ && o.u.o) {
                    JsVal proto = get_prop(ce_ctor[r], "prototype");
                    if (proto.t == JV_OBJ && proto.u.o)
                        o.u.o->proto = proto.u.o;
                }
            }
        }
    }
}

static JsVal n_custom_elements_define(JsVal t, JsVal *a, int c)
{
    (void)t;
    if (c < 2 || a[0].t != JV_STR || !a[0].u.s || !is_callable(a[1]))
        return v_undef();
    if (ce_count >= CE_MAX)
        return v_undef();
    int n = 0;
    while (a[0].u.s->s[n] && n < 63) { ce_name[ce_count][n] = a[0].u.s->s[n]; n++; }
    ce_name[ce_count][n] = 0;
    ce_ctor[ce_count] = a[1];
    ce_count++;
    custom_elements_upgrade();
    return v_undef();
}
static JsVal n_custom_elements_get(JsVal t, JsVal *a, int c)
{
    (void)t;
    if (c < 1 || a[0].t != JV_STR || !a[0].u.s)
        return v_undef();
    for (int r = 0; r < ce_count; r++)
        if (strcmp(ce_name[r], a[0].u.s->s) == 0)
            return ce_ctor[r];
    return v_undef();
}
static JsVal n_custom_elements_whenDefined(JsVal t, JsVal *a, int c)
{
    (void)t;(void)a;(void)c;
    JsObj *p = mk_obj(KJ_PLAIN);
    if (p) raw_set(p, "then", mk_native("then", n_noop));
    return p ? v_obj(p) : v_undef();
}

static void install_globals(JsEnv *g)
{
    /* prototypes */
    proto_object = mk_obj(KJ_PLAIN); if (proto_object) proto_object->proto = 0;
    proto_html_element = mk_obj(KJ_PLAIN); if (proto_html_element) proto_html_element->proto = proto_object;
    proto_array = mk_obj(KJ_PLAIN); if (proto_array) proto_array->proto = proto_object;
    proto_string = mk_obj(KJ_PLAIN); if (proto_string) proto_string->proto = proto_object;
    proto_number = mk_obj(KJ_PLAIN); if (proto_number) proto_number->proto = proto_object;
    proto_boolean = mk_obj(KJ_PLAIN); if (proto_boolean) proto_boolean->proto = proto_object;
    proto_function = mk_obj(KJ_PLAIN); if (proto_function) proto_function->proto = proto_object;
    proto_error = mk_obj(KJ_PLAIN); if (proto_error) proto_error->proto = proto_object;
    proto_map = mk_obj(KJ_PLAIN); if (proto_map) proto_map->proto = proto_object;
    proto_set = mk_obj(KJ_PLAIN); if (proto_set) proto_set->proto = proto_object;
    proto_promise = mk_obj(KJ_PLAIN); if (proto_promise) proto_promise->proto = proto_object;
    proto_regexp = mk_obj(KJ_PLAIN); if (proto_regexp) proto_regexp->proto = proto_object;
    proto_date = mk_obj(KJ_PLAIN); if (proto_date) proto_date->proto = proto_object;

    static const char *const arr_methods[] = {
        "push","pop","shift","unshift","join","indexOf","lastIndexOf","includes",
        "slice","splice","concat","reverse","forEach","map","filter","reduce",
        "reduceRight","find","findIndex","findLast","findLastIndex","some","every",
        "flat","flatMap","at","fill","sort","keys","values","entries","toString", 0
    };
    add_methods(proto_array, arr_methods);

    static const char *const str_methods[] = {
        "charAt","charCodeAt","at","indexOf","lastIndexOf","slice","substring",
        "substr","toUpperCase","toLowerCase","trim","trimStart","trimEnd",
        "startsWith","endsWith","includes","repeat","padStart","padEnd","concat",
        "split","replace","replaceAll","toString","valueOf","match", 0
    };
    add_methods(proto_string, str_methods);

    static const char *const map_methods[] = {
        "set","get","has","delete","clear","forEach","keys","values","entries","add", 0
    };
    add_methods(proto_map, map_methods);
    add_methods(proto_set, map_methods);

    static const char *const prom_methods[] = { "then","catch","finally", 0 };
    add_methods(proto_promise, prom_methods);

    static const char *const re_methods[] = { "test","exec","toString", 0 };
    add_methods(proto_regexp, re_methods);

    /* override native2 dispatch methods with per-kind dispatchers */
    for (JsProp *p = proto_array ? proto_array->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_array_method;
    for (JsProp *p = proto_string ? proto_string->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_string_method;
    for (JsProp *p = proto_map ? proto_map->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_map_method;
    for (JsProp *p = proto_set ? proto_set->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_map_method;
    for (JsProp *p = proto_promise ? proto_promise->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_promise_method;
    for (JsProp *p = proto_regexp ? proto_regexp->props : 0; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_regexp_method;
    raw_set(proto_object, "hasOwnProperty", mk_method("hasOwnProperty"));
    raw_set(proto_object, "toString", mk_method("toString"));
    raw_set(proto_object, "valueOf", mk_method("valueOf"));
    for (JsProp *p = proto_object->props; p; p = p->next)
        if (p->val.t == JV_OBJ && p->val.u.o) p->val.u.o->native2 = n_object_method;

    /* global console */
    JsObj *console = mk_obj(KJ_PLAIN);
    raw_set(console, "log", mk_native("log", n_log));
    raw_set(console, "info", mk_native("info", n_log));
    raw_set(console, "warn", mk_native("warn", n_log));
    raw_set(console, "error", mk_native("error", n_log));
    env_define(g, "console", v_obj(console));

    /* Math */
    static const char *const math_names[] = {
        "abs","floor","ceil","round","sqrt","pow","max","min","random","trunc",
        "sign","imul","clz32","log","sin","cos","tan", 0
    };
    JsObj *math = make_static_ns("Math", math_names);
    raw_set(math, "PI", v_num(3));
    raw_set(math, "E", v_num(2));
    env_define(g, "Math", v_obj(math));

    /* JSON */
    static const char *const json_names[] = { "parse","stringify", 0 };
    env_define(g, "JSON", v_obj(make_static_ns("JSON", json_names)));

    /* Object */
    static const char *const obj_names[] = {
        "keys","values","entries","assign","create","freeze","isFrozen",
        "seal","isSealed","preventExtensions","fromEntries","getOwnPropertyNames", 0
    };
    JsObj *objctor = make_static_ns("Object", obj_names);
    if (proto_object && !proto_object->props) proto_object->proto = proto_object;
    env_define(g, "Object", v_obj(objctor));

    /* Array constructor + static */
    static const char *const arr_names[] = { "isArray","from","of", 0 };
    JsObj *arrctor = make_static_ns("Array", arr_names);
    raw_set(arrctor, "prototype", v_obj(proto_array));
    env_define(g, "Array", v_obj(arrctor));

    /* String / Number / Boolean / Function */
    static const char *const str_names[] = { "fromCharCode", 0 };
    JsObj *strctor = make_static_ns("String", str_names);
    raw_set(strctor, "prototype", v_obj(proto_string));
    env_define(g, "String", v_obj(strctor));

    static const char *const num_names[] = {
        "isNaN","isFinite","isInteger","parseInt","parseFloat", 0
    };
    JsObj *numctor = make_static_ns("Number", num_names);
    raw_set(numctor, "prototype", v_obj(proto_number));
    raw_set(numctor, "MAX_SAFE_INTEGER", v_num(9007199254740991LL));
    raw_set(numctor, "MIN_SAFE_INTEGER", v_num(-9007199254740991LL));
    env_define(g, "Number", v_obj(numctor));
    JsObj *boolctor = make_static_ns("Boolean", (const char *const[]){0});
    raw_set(boolctor, "prototype", v_obj(proto_boolean));
    env_define(g, "Boolean", v_obj(boolctor));

    static const char *const date_names[] = { "now", 0 };
    JsObj *datector = make_static_ns("Date", date_names);
    env_define(g, "Date", v_obj(datector));

    /* Error constructors */
    env_define(g, "Error", mk_native("Error", n_named_error));
    env_define(g, "TypeError", mk_native("TypeError", n_named_error));
    env_define(g, "RangeError", mk_native("RangeError", n_named_error));
    env_define(g, "ReferenceError", mk_native("ReferenceError", n_named_error));
    env_define(g, "SyntaxError", mk_native("SyntaxError", n_named_error));

    /* Promise */
    static const char *const prom_names[] = { "resolve","reject","all","race", 0 };
    JsObj *promctor = make_static_ns("Promise", prom_names);
    raw_set(promctor, "prototype", v_obj(proto_promise));
    promctor->kind = KJ_NATIVE;
    promctor->native = n_promise_ctor;
    env_define(g, "Promise", v_obj(promctor));

    /* Map / Set */
    JsObj *mapctor = make_static_ns("Map", (const char *const[]){0});
    raw_set(mapctor, "prototype", v_obj(proto_map));
    mapctor->kind = KJ_NATIVE;
    mapctor->native = n_map_ctor;
    env_define(g, "Map", v_obj(mapctor));
    JsObj *setctor = make_static_ns("Set", (const char *const[]){0});
    raw_set(setctor, "prototype", v_obj(proto_set));
    setctor->kind = KJ_NATIVE;
    setctor->native = n_set_ctor;
    env_define(g, "Set", v_obj(setctor));
    env_define(g, "WeakMap", v_obj(mapctor));
    env_define(g, "WeakSet", v_obj(setctor));

    /* RegExp */
    JsObj *regctor = make_static_ns("RegExp", (const char *const[]){0});
    raw_set(regctor, "prototype", v_obj(proto_regexp));
    regctor->kind = KJ_NATIVE;
    regctor->native = n_regexp_ctor;
    env_define(g, "RegExp", v_obj(regctor));

    /* DOM + window */
    dom_doc_obj = mk_obj(KJ_DOC);
    if (dom_doc_obj) dom_doc_obj->index = 0;
    env_define(g, "document", dom_doc_obj ? v_obj(dom_doc_obj) : v_null());
    dom_win_obj = mk_obj(KJ_WINDOW);
    env_define(g, "window", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "self", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "globalThis", dom_win_obj ? v_obj(dom_win_obj) : v_null());

    /* location */
    JsObj *loc = mk_obj(KJ_PLAIN);
    const char *u = js_page_url[0] ? js_page_url : "about:blank";
    raw_set(loc, "href", v_str(u));
    const char *p = u;
    const char *scheme_end = str_find(p, (int)strlen(p), "://", 3, 0) >= 0 ? p + str_find(p, (int)strlen(p), "://", 3, 0) : 0;
    char proto_s[16]; int pn = 0;
    if (scheme_end) {
        while (p + pn < scheme_end && pn < 10) { proto_s[pn] = p[pn]; pn++; }
        proto_s[pn++] = ':';
    } else { proto_s[0] = 0; }
    proto_s[pn] = 0;
    raw_set(loc, "protocol", v_str(proto_s));
    raw_set(loc, "reload", mk_native("reload", n_location_reload));
    raw_set(loc, "assign", mk_native("assign", n_location_assign));
    raw_set(loc, "replace", mk_native("replace", n_location_assign));
    const char *host = scheme_end ? scheme_end + 3 : "";
    const char *he = host;
    while (*he && *he != '/' && *he != '?' && *he != '#') he++;
    char host_s[128]; int hn = (int)(he - host); if (hn > 120) hn = 120;
    for (int i = 0; i < hn; i++) host_s[i] = host[i];
    host_s[hn] = 0;
    raw_set(loc, "host", v_str(host_s));
    raw_set(loc, "hostname", v_str(host_s));
    const char *path = (*he == '/') ? he : "/";
    const char *pe = path;
    while (*pe && *pe != '?' && *pe != '#') pe++;
    char path_s[128]; int pthn = (int)(pe - path); if (pthn > 120) pthn = 120;
    for (int i = 0; i < pthn; i++) path_s[i] = path[i];
    path_s[pthn] = 0;
    raw_set(loc, "pathname", v_str(path_s));
    raw_set(loc, "search", v_str(""));
    raw_set(loc, "hash", v_str(""));
    char origin_s[192]; int on = 0;
    for (int i = 0; i < pn && on < 180; i++) origin_s[on++] = proto_s[i];
    if (pn) { origin_s[on++] = '/'; origin_s[on++] = '/'; }
    for (int i = 0; i < hn && on < 180; i++) origin_s[on++] = host_s[i];
    origin_s[on] = 0;
    raw_set(loc, "origin", v_str(origin_s));
    env_define(g, "location", v_obj(loc));

    /* timers, encoding, misc */
    env_define(g, "setTimeout", mk_native("setTimeout", n_set_timeout));
    env_define(g, "setInterval", mk_native("setInterval", n_set_interval));
    env_define(g, "clearTimeout", mk_native("clearTimeout", n_clear_timer));
    env_define(g, "clearInterval", mk_native("clearInterval", n_clear_timer));
    env_define(g, "queueMicrotask", mk_native("queueMicrotask", n_queue_microtask));
    env_define(g, "parseInt", mk_native("parseInt", n_parse_int));
    env_define(g, "parseFloat", mk_native("parseFloat", n_parse_int));
    env_define(g, "isNaN", mk_native("isNaN", n_is_nan));
    env_define(g, "isFinite", mk_native("isFinite", n_is_finite));
    env_define(g, "fetch", mk_native("fetch", n_fetch));
    env_define(g, "encodeURIComponent", mk_native("encodeURIComponent", n_encode_component));
    env_define(g, "decodeURIComponent", mk_native("decodeURIComponent", n_decode_component));
    env_define(g, "encodeURI", mk_native("encodeURI", n_encode_component));
    env_define(g, "decodeURI", mk_native("decodeURIComponent", n_decode_component));
    env_define(g, "atob", mk_native("atob", n_atob));
    env_define(g, "btoa", mk_native("btoa", n_btoa));
    env_define(g, "btoa", mk_native("btoa", n_btoa));
    JsVal urlCtorV = mk_native("URL", n_url_ctor);
    if (urlCtorV.t == JV_OBJ && urlCtorV.u.o)
        raw_set(urlCtorV.u.o, "createObjectURL", mk_native("createObjectURL", n_url_createobjecturl));
    env_define(g, "URL", urlCtorV);
    env_define(g, "Blob", mk_native("Blob", n_blob_ctor));
    env_define(g, "File", mk_native("Blob", n_blob_ctor));
    env_define(g, "FormData", mk_native("FormData", n_formdata_ctor));
    env_define(g, "Headers", mk_native("Headers", n_headers_ctor));
    env_define(g, "AbortController", mk_native("AbortController", n_abortcontroller_ctor));
    env_define(g, "Event", mk_native("Event", n_event_ctor));
    env_define(g, "Worker", mk_native("Worker", n_blob_ctor));
    env_define(g, "Notification", mk_native("Notification", n_event_ctor));
    env_define(g, "CustomEvent", mk_native("CustomEvent", n_customevent_ctor));
    env_define(g, "URLSearchParams", mk_native("URLSearchParams", n_searchparams_ctor));
    env_define(g, "TextEncoder", mk_native("TextEncoder", n_encoder_ctor));
    env_define(g, "TextDecoder", mk_native("TextDecoder", n_encoder_ctor));
    env_define(g, "navigator", v_obj(mk_obj(KJ_PLAIN)));
    raw_set(env_get(g, "navigator").u.o, "userAgent", v_str("ReverticalOS Browser"));
    raw_set(env_get(g, "navigator").u.o, "language", v_str("en-US"));
    raw_set(env_get(g, "navigator").u.o, "onLine", v_bool(1));
    JsObj *clip = mk_obj(KJ_PLAIN);
    if (clip) {
        raw_set(clip, "readText", mk_native("readText", n_elem_null_method));
        raw_set(clip, "writeText", mk_native("writeText", n_elem_noop));
    }
    raw_set(env_get(g, "navigator").u.o, "clipboard", clip ? v_obj(clip) : v_null());
    raw_set(env_get(g, "navigator").u.o, "platform", v_str("Linux x86_64"));
    raw_set(env_get(g, "navigator").u.o, "vendor", v_str(""));
    JsObj *uaData = mk_obj(KJ_PLAIN);
    if (uaData) raw_set(uaData, "brands", make_array());
    raw_set(env_get(g, "navigator").u.o, "userAgentData", uaData ? v_obj(uaData) : v_null());

    env_define(g, "NaN", v_num(0));
    env_define(g, "Infinity", v_num(0));
    env_define(g, "undefined", v_undef());
    env_define(g, "print", mk_native("print", n_log));
    env_define(g, "addEventListener", mk_native("addEventListener", n_elem_add_event));
    env_define(g, "removeEventListener", mk_native("removeEventListener", n_elem_remove_event));
    env_define(g, "dispatchEvent", mk_native("dispatchEvent", n_elem_dispatch_event));

    /* custom elements + observers (minimal) */
    JsObj *ce = mk_obj(KJ_PLAIN);
    if (ce) {
        raw_set(ce, "define", mk_native("define", n_custom_elements_define));
        raw_set(ce, "get", mk_native("get", n_custom_elements_get));
        raw_set(ce, "whenDefined", mk_native("whenDefined", n_custom_elements_whenDefined));
        raw_set(ce, "upgrade", mk_native("upgrade", n_noop));
    }
    env_define(g, "customElements", ce ? v_obj(ce) : v_null());
    JsVal heCtorV = mk_native("HTMLElement", n_html_element_ctor);
    JsObj *heCtor = (heCtorV.t == JV_OBJ) ? heCtorV.u.o : 0;
    if (heCtor && proto_html_element) raw_set(heCtor, "prototype", v_obj(proto_html_element));
    env_define(g, "HTMLElement", heCtor ? v_obj(heCtor) : v_null());
    JsVal elCtorV = mk_native("Element", n_html_element_ctor);
    JsObj *elCtor = (elCtorV.t == JV_OBJ) ? elCtorV.u.o : 0;
    if (elCtor && proto_html_element) raw_set(elCtor, "prototype", v_obj(proto_html_element));
    env_define(g, "Element", elCtor ? v_obj(elCtor) : v_null());
    env_define(g, "IntersectionObserver", mk_native("IntersectionObserver", n_observer_ctor));
    env_define(g, "MutationObserver", mk_native("MutationObserver", n_observer_ctor));
    env_define(g, "ResizeObserver", mk_native("ResizeObserver", n_observer_ctor));
    env_define(g, "PerformanceObserver", mk_native("PerformanceObserver", n_observer_ctor));

    /* YouTube early globals */
    JsObj *ytcsi = mk_obj(KJ_PLAIN);
    if (ytcsi) {
        raw_set(ytcsi, "tick", mk_native("tick", n_noop));
        raw_set(ytcsi, "gt", mk_native("gt", n_noop));
        raw_set(ytcsi, "now", mk_native("now", n_perf_now));
        raw_set(ytcsi, "setStart", mk_native("setStart", n_noop));
        raw_set(ytcsi, "infoGel", mk_native("infoGel", n_noop));
    }
    env_define(g, "ytcsi", ytcsi ? v_obj(ytcsi) : v_null());
    env_define(g, "unhandledErrorCount", v_num(0));
    env_define(g, "unhandledErrorMessages", make_array());
    if (dom_win_obj) raw_set(dom_win_obj, "ytcsi", ytcsi ? v_obj(ytcsi) : v_null());

    JsObj *ytcfg = mk_obj(KJ_PLAIN);
    if (ytcfg) {
        raw_set(ytcfg, "set", mk_native("set", n_noop));
        raw_set(ytcfg, "get", mk_native("get", n_noop));
        raw_set(ytcfg, "data_", v_obj(mk_obj(KJ_PLAIN)));
    }
    env_define(g, "ytcfg", ytcfg ? v_obj(ytcfg) : v_null());
    if (dom_win_obj) raw_set(dom_win_obj, "ytcfg", ytcfg ? v_obj(ytcfg) : v_null());

    JsObj *polymer = mk_obj(KJ_PLAIN);
    if (polymer) {
        raw_set(polymer, "dom", v_obj(mk_obj(KJ_PLAIN)));
        raw_set(polymer, "updateStyles", mk_native("updateStyles", n_noop));
    }
    env_define(g, "Polymer", polymer ? v_obj(polymer) : v_null());
    if (dom_win_obj) raw_set(dom_win_obj, "Polymer", polymer ? v_obj(polymer) : v_null());

    /* storage */
    JsObj *storage = mk_obj(KJ_PLAIN);
    if (storage) {
        raw_set(storage, "getItem", mk_native("getItem", n_elem_null_method));
        raw_set(storage, "setItem", mk_native("setItem", n_elem_noop));
        raw_set(storage, "removeItem", mk_native("removeItem", n_elem_noop));
        raw_set(storage, "clear", mk_native("clear", n_elem_noop));
        raw_set(storage, "key", mk_native("key", n_elem_null_method));
        raw_set(storage, "length", v_num(0));
    }
    env_define(g, "localStorage", storage ? v_obj(storage) : v_null());
    env_define(g, "sessionStorage", storage ? v_obj(storage) : v_null());
    if (dom_win_obj) {
        raw_set(dom_win_obj, "localStorage", storage ? v_obj(storage) : v_null());
        raw_set(dom_win_obj, "sessionStorage", storage ? v_obj(storage) : v_null());
    }

    /* history */
    JsObj *history = mk_obj(KJ_PLAIN);
    if (history) {
        raw_set(history, "pushState", mk_native("pushState", n_elem_noop));
        raw_set(history, "replaceState", mk_native("replaceState", n_elem_noop));
        raw_set(history, "back", mk_native("back", n_elem_noop));
        raw_set(history, "forward", mk_native("forward", n_elem_noop));
        raw_set(history, "go", mk_native("go", n_elem_noop));
        raw_set(history, "length", v_num(1));
        raw_set(history, "state", v_null());
    }
    env_define(g, "history", history ? v_obj(history) : v_null());
    if (dom_win_obj) raw_set(dom_win_obj, "history", history ? v_obj(history) : v_null());

    /* crypto */
    JsObj *crypto = mk_obj(KJ_PLAIN);
    if (crypto) {
        raw_set(crypto, "randomUUID", mk_native("randomUUID", n_crypto_randomuuid));
        raw_set(crypto, "getRandomValues", mk_native("getRandomValues", n_crypto_getrandomvalues));
    }
    env_define(g, "crypto", crypto ? v_obj(crypto) : v_null());
    if (dom_win_obj) raw_set(dom_win_obj, "crypto", crypto ? v_obj(crypto) : v_null());

    /* window aliases */
    env_define(g, "self", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "top", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "parent", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "isSecureContext", v_bool(0));
    env_define(g, "onerror", mk_native("onerror", n_elem_noop));
    env_define(g, "onunhandledrejection", mk_native("onunhandledrejection", n_elem_noop));

    /* grecaptcha emulation */
    grecaptcha_obj = mk_obj(KJ_PLAIN);
    raw_set(grecaptcha_obj, "render", mk_native("render", n_grecaptcha_render));
    raw_set(grecaptcha_obj, "reset", mk_native("reset", n_grecaptcha_reset));
    raw_set(grecaptcha_obj, "ready", mk_native("ready", n_grecaptcha_readyfn));
    raw_set(grecaptcha_obj, "execute", mk_native("execute", n_grecaptcha_execute));
    raw_set(grecaptcha_obj, "getResponse", mk_native("getResponse", n_grecaptcha_getresponse));
    env_define(g, "grecaptcha", v_obj(grecaptcha_obj));

    /* misc globals Nysara may touch early */
    env_define(g, "requestAnimationFrame", mk_native("requestAnimationFrame", n_raf));
    env_define(g, "requestIdleCallback", mk_native("requestIdleCallback", n_raf));
    env_define(g, "cancelAnimationFrame", mk_native("cancelAnimationFrame", n_clear_timer));
    env_define(g, "performance", v_obj(make_static_ns("performance", (const char *const[]){ "now", 0 })));
}

/* ------------------------------------------------------------------------- */
/*  Host hooks and public API                                                */
/* ------------------------------------------------------------------------- */
static int js_started;
static int js_in_pump;

static int js_host_http(const char *method, const char *url,
                        const char *headers, const char *body,
                        char *out, int max, int *status_out)
{
    extern int js_net_http_impl(const char *method, const char *url,
                                const char *headers, const char *body,
                                char *out, int max, int *status_out);
    return js_net_http_impl(method, url, headers, body, out, max, status_out);
}

static void js_fire_script_event(int node, const char *type)
{
    if (node > 0)
        dispatch_event(node, type, 0);
}

/* Find a clickable element under a point (browser coordinates in page space). */
static int node_has_click_handler(int node)
{
    for (JsListener *l = listeners; l; l = l->next)
        if (l->node == node && strcmp(l->type, "click") == 0)
            return 1;
    JsVal o = dom_mk_node(node);
    if (o.t == JV_OBJ && o.u.o) {
        JsVal h = raw_get(o.u.o, "onclick");
        if (is_callable(h))
            return 1;
    }
    return 0;
}

int js_dom_click_at(int px, int py)
{
    if (!js_started || js_failed) return 0;
    /* Native reCAPTCHA anchor box (rendered before the JS widget took over). */
    if (grecaptcha_widget_node >= 0) {
        int x = 0, y = 0, w = 0, h = 0;
        html_dom_box(grecaptcha_widget_node, &x, &y, &w, &h);
        if (w > 0 && h > 0 && px >= x && px < x + w && py >= y && py < y + h) {
            js_recaptcha_click();
            return 1;
        }
    }
    /* Walk up from the topmost element under the point so a click on a
       child (an icon or label) still reaches the ancestor that registered
       the listener, e.g. the reCAPTCHA anchor box. */
    int node = html_dom_hit(px, py);
    int target = -1;
    for (int guard = 0; guard < 64 && node > 0; guard++) {
        if (node_has_click_handler(node)) { target = node; break; }
        node = html_dom_parent(node);
    }
    if (target > 0) {
        dispatch_event(target, "click", 1);
        js_drain_microtasks();
        if (js_exc) { js_exc = 0; }
        return 1;
    }
    /* Fallback: any element with an onclick handler. */
    int best = -1;
    for (int i = 1; i < JS_DOM_CACHE_MAX; i++) {
        JsObj *o = dom_cache[i];
        if (!o || o->kind != KJ_ELEMENT) continue;
        JsVal h = raw_get(o, "onclick");
        if (!is_callable(h)) continue;
        int x = 0, y = 0, w = 0, hgt = 0;
        html_dom_box(i, &x, &y, &w, &hgt);
        if (w <= 0 || hgt <= 0) continue;
        if (px >= x && px < x + w && py >= y && py < y + hgt) {
            if (best < 0) best = i;
        }
    }
    if (best > 0) {
        dispatch_event(best, "click", 1);
        js_drain_microtasks();
        if (js_exc) { js_exc = 0; }
        return 1;
    }
    return 0;
}

void js_reset(void)
{
    /* Release the previous page's arena. */
    /* Schedule pending microtasks/timers are dropped. */
    job_head = job_tail = 0;
    job_count = 0;
    for (int i = 0; i < JS_TIMER_MAX; i++) jt[i].used = 0;
    jt_next = 1;
    js_exc = 0;
    js_exc_val = v_undef();
    js_flow = 0;
    js_retval = v_undef();
    js_this = v_undef();
    js_depth = 0;
    js_failed = 0;
    js_error[0] = 0;
    js_started = 0;
    js_in_pump = 0;
    js_ops = 0;
    js_reload_pending = 0;
    js_grecaptcha_ready = 0;
    grecaptcha_widget_node = -1;
    grecaptcha_cb = v_undef();
    grecaptcha_dark = 1;
    grecaptcha_token = v_undef();
    /* DOM objects live in the arena so pointers are reset together. */
    listeners = 0;
    dom_doc_obj = 0;
    dom_win_obj = 0;
    grecaptcha_obj = 0;
    for (int i = 0; i < JS_DOM_CACHE_MAX; i++) dom_cache[i] = 0;
    dom_focus_node = 0;
    proto_object = proto_array = proto_function = proto_string = 0;
    proto_number = proto_boolean = proto_error = proto_regexp = 0;
    proto_map = proto_set = proto_promise = proto_date = 0;
    globals = 0;
    /* free arena chunks last (after nothing reads them) */
    js_arena_free();
    p_src = 0; p_len = 0; p_pos = 0; p_line = 1; p_regex_ok = 1; p_no_in = 0;
    memset(&tok, 0, sizeof(tok));
}

static void js_eval_external(const char *src, int len)
{
    if (!js_started || !globals || js_failed || !src || len <= 0)
        return;
    const char *s_src = p_src;
    int s_len = p_len, s_pos = p_pos, s_line = p_line;
    int s_re = p_regex_ok, s_noin = p_no_in;
    Token s_tok = tok;

    p_src = src;
    p_len = len;
    p_pos = 0;
    p_line = 1;
    p_regex_ok = 1;
    p_no_in = 0;
    tok_next();
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF && !js_failed) {
        int before = p_pos;
        Node *st = parse_statement();
        if (st && st->type != N_NONE)
            nd_append(&head, &tail, st);
        if (p_pos == before && tok.kind != TK_EOF)
            break;
    }
    if (!js_failed) {
        JsEnv *e = globals;
        hoist_block_lets(head, e);
        hoist_decls(head, e);
        int saved_ops = js_ops;
        js_ops = 0;
        for (Node *st = head; st && !js_failed && !js_exc; st = st->next)
            eval_stmt(st, e);
        js_ops = saved_ops;
        if (js_exc) { js_exc = 0; js_exc_val = v_undef(); }
        js_drain_microtasks();
    }
    p_src = s_src;
    p_len = s_len;
    p_pos = s_pos;
    p_line = s_line;
    p_regex_ok = s_re;
    p_no_in = s_noin;
    tok = s_tok;
}

void js_load(const char *src, int len, const char *url)
{
    js_reset();
    js_page_url[0] = 0;
    if (url) {
        int n = 0;
        while (url[n] && n < (int)sizeof(js_page_url) - 1) {
            js_page_url[n] = url[n];
            n++;
        }
        js_page_url[n] = 0;
    }
    js_started = 1;
    globals = env_new(0);
    if (!globals) { js_fail("out of memory"); return; }
    globals->is_func = 1;
    install_globals(globals);
    if (!src || len <= 0)
        return;
    p_src = src;
    p_len = len;
    p_pos = 0;
    p_line = 1;
    p_regex_ok = 1;
    p_no_in = 0;
    tok_next();
    Node *head = 0, *tail = 0;
    while (tok.kind != TK_EOF && !js_failed) {
        int before = p_pos;
        Node *st = parse_statement();
        if (st && st->type != N_NONE)
            nd_append(&head, &tail, st);
        if (p_pos == before && tok.kind != TK_EOF) {
            js_fail("syntax error: parser stalled");
            break;
        }
    }
    if (js_failed)
        return;
    /* Top-level: lexical declarations live in globals; hoist functions */
    JsEnv *e = globals;
    hoist_block_lets(head, e);
    hoist_decls(head, e);
    js_ops = 0;
    for (Node *st = head; st && !js_failed && !js_exc; st = st->next)
        eval_stmt(st, e);
    js_drain_microtasks();
    if (!js_failed && !js_exc) {
        /* invoke connectedCallback on upgraded custom elements */
        for (int r = 0; r < ce_count; r++) {
            for (int i = 1; i < html_dom_count(); i++) {
                const char *tag = html_dom_tag(i);
                if (!tag || strcmp(tag, ce_name[r]) != 0) continue;
                JsVal o = dom_mk_node(i);
                if (o.t != JV_OBJ || !o.u.o) continue;
                JsVal cb = get_prop(o, "connectedCallback");
                if (is_callable(cb)) {
                    JsVal rv = call_value(cb, o, 0, 0);
                    if (js_exc) { js_exc = 0; }
                    (void)rv;
                }
            }
        }
        dispatch_event(0, "DOMContentLoaded", 1);
        if (!js_exc) dispatch_event(-1, "load", 0);
    }
    if (js_exc) {
        JsVal ev = js_exc_val;
        js_exc = 0;
        JsVal es = to_strv(ev);
        if (ev.t == JV_OBJ && ev.u.o && ev.u.o->kind == KJ_ERROR)
            es = to_strv(ev);
        js_fail_set("Uncaught", es.t == JV_STR && es.u.s ? es.u.s->s : "exception");
    }
}

int js_active(void) { return js_started && globals != 0 && !js_failed; }

const char *js_error_text(void)
{
    return js_error[0] ? js_error : "script error";
}

void js_pump(void)
{
    if (!js_started || js_failed || !globals || js_in_pump) return;
    js_in_pump = 1;
    js_ops = 0;
    js_drain_microtasks();
    u64 now = timer_ms();
    for (int i = 0; i < JS_TIMER_MAX; i++) {
        JsTimer2 *t = &jt[i];
        if (!t->used || now < t->at) continue;
        if (!t->repeating) t->used = 0;
        else t->at = now + (t->every ? t->every : 1);
        JsVal fn = t->fn, a = t->arg;
        call_value(fn, v_undef(), &a, 1);
        if (js_exc) { js_exc = 0; }
        js_drain_microtasks();
    }
    js_in_pump = 0;
}

/* DOM event entry points called from the browser UI. */
void js_dom_click(int field_index)
{
    if (!js_started || !globals || js_failed) return;
    (void)field_index;
    if (field_index >= 0 && field_index < html_page.field_count) {
        /* fields map to DOM nodes through html_field_node if present */
        int node = html_dom_field_node(field_index);
        if (node >= 0) { dom_focus_node = node; dispatch_event(node, "click", 1); }
    }
    js_drain_microtasks();
    if (js_exc) { js_exc = 0; }
}

void js_dom_input(int field_index, const char *value)
{
    if (!js_started || !globals || js_failed) return;
    int node = html_dom_field_node(field_index);
    if (node >= 0) {
        if (value) html_dom_set_value(node, value);
        dispatch_event(node, "input", 1);
        dispatch_event(node, "change", 1);
    }
    js_drain_microtasks();
    if (js_exc) { js_exc = 0; }
}

void js_dom_submit(int field_index)
{
    if (!js_started || !globals || js_failed) return;
    int node = html_dom_field_node(field_index);
    if (node >= 0) {
        for (int p = node; p > 0; p = html_dom_parent(p))
            if (strcmp(html_dom_tag(p), "form") == 0) { node = p; break; }
        dispatch_event(node, "submit", 1);
    }
    js_drain_microtasks();
    if (js_exc) { js_exc = 0; }
}

/* Accessors used by the UI for cookies. */
const char *js_cookie_header(void) { return js_cookie_jar; }
void js_set_cookie(const char *name, const char *value) { js_cookie_store(name, value); }
void js_set_cookie_from_header(const char *sc)
{
    if (!sc) return;
    char name[64], value[256];
    int i = 0;
    while (sc[i] == ' ' || sc[i] == '\t') i++;
    int nn = 0;
    while (sc[i] && sc[i] != '=' && sc[i] != ';' && nn < 63)
        name[nn++] = sc[i++];
    while (nn > 0 && (name[nn - 1] == ' ' || name[nn - 1] == '\t')) nn--;
    name[nn] = 0;
    if (sc[i] == '=') {
        i++;
        while (sc[i] == ' ' || sc[i] == '\t') i++;
        int vn = 0;
        while (sc[i] && sc[i] != ';' && vn < 255)
            value[vn++] = sc[i++];
        while (vn > 0 && (value[vn - 1] == ' ' || value[vn - 1] == '\t')) vn--;
        value[vn] = 0;
        if (name[0]) js_cookie_store(name, value);
    }
}
const char *js_location_url(void) { return js_page_url; }

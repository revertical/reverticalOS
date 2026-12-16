/* A compact JavaScript engine and DOM-lite binding.  See js.h for the
 * supported subset.  The interpreter is a hand-written recursive descent
 * parser over a token stream, an AST in a static node pool, and a tree-walking
 * evaluator.  Everything else (objects, strings, environments, closures)
 * lives in a page-lifetime arena, so a navigation resets the engine at once
 * and no garbage collector is needed.
 */

#include "js.h"
#include "html.h"
#include "ws.h"
#include "timer.h"
#include "string.h"
#include "serial.h"
#include "mem.h"

typedef long long i64;
typedef unsigned long long u64;

/* ------------------------------------------------------------------------- */
/*  Arena                                                                    */
/* ------------------------------------------------------------------------- */
#define JS_HEAP (3u * 1024u * 1024u)

static u8 js_heap[JS_HEAP] __attribute__((aligned(16)));
static u32 js_used;
static int js_failed;
static char js_error[96];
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

static void *js_alloc(u32 n)
{
    n = (n + 15u) & ~15u;
    if (js_used + n > JS_HEAP) {
        js_fail("script is out of memory");
        return 0;
    }
    void *p = js_heap + js_used;
    js_used += n;
    return p;
}

static char *js_dup(const char *s)
{
    if (!s)
        s = "";
    int n = (int)strlen(s);
    char *p = (char *)js_alloc((u32)n + 1);
    if (!p)
        return 0;
    for (int i = 0; i <= n; i++)
        p[i] = s[i];
    return p;
}

static char *js_dup_len(const char *s, int n) __attribute__((unused));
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
    KJ_WINDOW
};

typedef JsVal (*JsNative)(JsVal thisv, JsVal *args, int argc);

struct JsProp {
    char *name;
    JsVal val;
    JsProp *next;
};

struct JsObj {
    u8 kind;
    u8 pad;
    u16 tag;
    int arr_len;
    int index;                  /* DOM field index */
    JsNative native;
    Node *fnode;
    JsEnv *env;
    JsProp *props;
};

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
    JsStr *r = make_jstr(s, (int)strlen(s));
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

static void raw_set(JsObj *o, const char *name, JsVal val)
{
    if (!o || !name)
        return;
    JsProp *p = find_prop(o, name);
    if (p) {
        p->val = val;
        return;
    }
    p = (JsProp *)js_alloc(sizeof(JsProp));
    if (!p)
        return;
    p->name = js_dup(name);
    p->val = val;
    p->next = o->props;
    o->props = p;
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
} JsBinding;

struct JsEnv {
    JsBinding *vars;
    JsEnv *parent;
};

static JsEnv *env_new(JsEnv *parent)
{
    JsEnv *e = (JsEnv *)js_alloc(sizeof(JsEnv));
    if (!e)
        return 0;
    e->vars = 0;
    e->parent = parent;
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

/* ------------------------------------------------------------------------- */
/*  AST                                                                      */
/* ------------------------------------------------------------------------- */
enum {
    N_NONE = 0, N_NUM, N_STR, N_IDENT, N_TRUE, N_FALSE, N_NULL, N_UNDEF,
    N_THIS, N_ARRAY, N_OBJECT, N_PROP, N_FUNC, N_CALL, N_MEMBER, N_INDEX,
    N_NEW, N_ASSIGN, N_BIN, N_UN, N_COND, N_SEQ, N_UPDATE,
    N_VAR, N_DECL, N_EXPR, N_BLOCK, N_IF, N_WHILE, N_DO, N_FOR, N_RETURN,
    N_BREAK, N_CONTINUE, N_EMPTY
};

struct Node {
    u8 type;
    u8 op;
    u16 pad;
    i32 a, b, c, d;
    i32 list;
    i32 next;
    i64 num;
    const char *str;
};

#define JS_NODE_MAX 4096
#define NNIL 0

static Node nodes[JS_NODE_MAX];
static int node_used = 1;

static Node *nd(int type)
{
    if (node_used >= JS_NODE_MAX) {
        js_fail("script is too large");
        return &nodes[0];
    }
    Node *n = &nodes[node_used++];
    memset(n, 0, sizeof(*n));
    n->type = (u8)type;
    n->a = n->b = n->c = n->d = n->list = n->next = NNIL;
    return n;
}

#define ND(i) (&nodes[(i)])

/* ------------------------------------------------------------------------- */
/*  Tokens and operators                                                     */
/* ------------------------------------------------------------------------- */
enum {
    OP_NONE = 0,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE, OP_SEQ, OP_SNE,
    OP_AND, OP_OR, OP_NOT, OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_ASSIGN, OP_ADD_A, OP_SUB_A, OP_MUL_A, OP_DIV_A, OP_MOD_A,
    OP_INC, OP_DEC, OP_TYPEOF, OP_DELETE,
    OP_QUESTION, OP_COLON, OP_DOT, OP_COMMA, OP_SEMI,
    OP_LPAREN, OP_RPAREN, OP_LBRACE, OP_RBRACE, OP_LBRACKET, OP_RBRACKET
};

enum {
    TK_EOF = 0, TK_NUM, TK_STR, TK_ID, TK_PUNC
};

static struct {
    int kind;
    int op;
    i64 num;
    char text[192];
} tok;

static const char *p_src;
static int p_len;
static int p_pos;

static int kw_is(const char *w)
{
    return tok.kind == TK_ID && strcmp(tok.text, w) == 0;
}

static void tok_next(void)
{
    tok.kind = TK_EOF;
    tok.op = OP_NONE;
    tok.text[0] = 0;

    while (p_pos < p_len) {
        char c = p_src[p_pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            p_pos++;
            continue;
        }
        if (c == '/' && p_pos + 1 < p_len && p_src[p_pos + 1] == '/') {
            p_pos += 2;
            while (p_pos < p_len && p_src[p_pos] != '\n')
                p_pos++;
            continue;
        }
        if (c == '/' && p_pos + 1 < p_len && p_src[p_pos + 1] == '*') {
            p_pos += 2;
            while (p_pos + 1 < p_len &&
                   !(p_src[p_pos] == '*' && p_src[p_pos + 1] == '/'))
                p_pos++;
            p_pos += 2;
            continue;
        }
        break;
    }
    if (p_pos >= p_len)
        return;

    char c = p_src[p_pos];

    if (c >= '0' && c <= '9') {
        tok.kind = TK_NUM;
        i64 v = 0;
        if (c == '0' && p_pos + 1 < p_len &&
            (p_src[p_pos + 1] == 'x' || p_src[p_pos + 1] == 'X')) {
            p_pos += 2;
            int seen = 0;
            while (p_pos < p_len) {
                char h = p_src[p_pos];
                int d;
                if (h >= '0' && h <= '9') d = h - '0';
                else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                else break;
                v = v * 16 + d;
                p_pos++;
                seen = 1;
            }
            if (!seen)
                v = 0;
        } else {
            while (p_pos < p_len && p_src[p_pos] >= '0' && p_src[p_pos] <= '9') {
                v = v * 10 + (p_src[p_pos] - '0');
                p_pos++;
            }
            /* Fractions are truncated: the kernel has no floating point. */
            if (p_pos < p_len && p_src[p_pos] == '.') {
                p_pos++;
                while (p_pos < p_len && p_src[p_pos] >= '0' &&
                       p_src[p_pos] <= '9')
                    p_pos++;
            }
            if (p_pos < p_len && (p_src[p_pos] == 'e' || p_src[p_pos] == 'E')) {
                p_pos++;
                if (p_pos < p_len && (p_src[p_pos] == '+' || p_src[p_pos] == '-'))
                    p_pos++;
                while (p_pos < p_len && p_src[p_pos] >= '0' &&
                       p_src[p_pos] <= '9')
                    p_pos++;
            }
        }
        tok.num = v;
        return;
    }

    if (c == '"' || c == '\'' || c == '`') {
        char q = c;
        p_pos++;
        int n = 0;
        while (p_pos < p_len && p_src[p_pos] != q) {
            char ch = p_src[p_pos++];
            if (ch == '\\' && p_pos < p_len) {
                char e = p_src[p_pos++];
                if (e == 'n') ch = '\n';
                else if (e == 't') ch = '\t';
                else if (e == 'r') ch = '\r';
                else if (e == 'b') ch = '\b';
                else if (e == 'f') ch = '\f';
                else if (e == '0') ch = 0;
                else ch = e;
            }
            if (n < (int)sizeof(tok.text) - 1)
                tok.text[n++] = ch;
        }
        if (p_pos < p_len)
            p_pos++;
        tok.text[n] = 0;
        tok.kind = TK_STR;
        return;
    }

    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$') {
        int n = 0;
        while (p_pos < p_len) {
            char h = p_src[p_pos];
            if (!((h >= 'a' && h <= 'z') || (h >= 'A' && h <= 'Z') ||
                  (h >= '0' && h <= '9') || h == '_' || h == '$'))
                break;
            if (n < (int)sizeof(tok.text) - 1)
                tok.text[n++] = h;
            p_pos++;
        }
        tok.text[n] = 0;
        tok.kind = TK_ID;
        return;
    }

    tok.kind = TK_PUNC;
    struct { const char *s; int op; } punct[] = {
        {"===", OP_SEQ}, {"!==", OP_SNE}, {"==", OP_EQ}, {"!=", OP_NE},
        {"<=", OP_LE}, {">=", OP_GE}, {"&&", OP_AND}, {"||", OP_OR},
        {"++", OP_INC}, {"--", OP_DEC}, {"+=", OP_ADD_A},
        {"-=", OP_SUB_A}, {"*=", OP_MUL_A}, {"/=", OP_DIV_A},
        {"%=", OP_MOD_A}, {"<<", OP_SHL}, {">>", OP_SHR},
        {"<", OP_LT}, {">", OP_GT}, {"+", OP_ADD}, {"-", OP_SUB},
        {"*", OP_MUL}, {"/", OP_DIV}, {"%", OP_MOD}, {"!", OP_NOT},
        {"~", OP_BXOR}, {"&", OP_BAND}, {"|", OP_BOR}, {"^", OP_BXOR},
        {"=", OP_ASSIGN}, {"?", OP_QUESTION}, {":", OP_COLON},
        {".", OP_DOT}, {",", OP_COMMA}, {";", OP_SEMI},
        {"(", OP_LPAREN}, {")", OP_RPAREN}, {"{", OP_LBRACE},
        {"}", OP_RBRACE}, {"[", OP_LBRACKET}, {"]", OP_RBRACKET},
    };
    for (unsigned i = 0; i < sizeof(punct) / sizeof(punct[0]); i++) {
        int l = (int)strlen(punct[i].s);
        if (p_pos + l <= p_len &&
            memcmp(p_src + p_pos, punct[i].s, (size_t)l) == 0) {
            tok.op = punct[i].op;
            p_pos += l;
            return;
        }
    }
    p_pos++;                     /* unknown byte: skip it */
    tok.op = OP_NONE;
}

static int accept_op(int op)
{
    if (tok.kind == TK_PUNC && tok.op == op) {
        tok_next();
        return 1;
    }
    return 0;
}

static int expect_op(int op)
{
    if (accept_op(op))
        return 1;
    js_fail("syntax error: unexpected token");
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Parser                                                                   */
/* ------------------------------------------------------------------------- */
static Node *parse_assign(void);
static Node *parse_stmt(void);
static Node *parse_block_body(void);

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
        n->str = js_dup(tok.text);
        tok_next();
        return n;
    }
    if (tok.kind == TK_ID) {
        if (strcmp(tok.text, "true") == 0) { tok_next(); return nd(N_TRUE); }
        if (strcmp(tok.text, "false") == 0) { tok_next(); return nd(N_FALSE); }
        if (strcmp(tok.text, "null") == 0) { tok_next(); return nd(N_NULL); }
        if (strcmp(tok.text, "undefined") == 0) { tok_next(); return nd(N_UNDEF); }
        if (strcmp(tok.text, "this") == 0) { tok_next(); return nd(N_THIS); }
        if (strcmp(tok.text, "function") == 0) {
            tok_next();
            Node *f = nd(N_FUNC);
            if (tok.kind == TK_ID && !kw_is("if")) {
                f->str = js_dup(tok.text);
                tok_next();
            }
            if (!expect_op(OP_LPAREN))
                return f;
            int head = NNIL, tail = NNIL;
            while (tok.kind != TK_EOF && !(tok.kind == TK_PUNC &&
                                           tok.op == OP_RPAREN)) {
                if (tok.kind == TK_ID) {
                    Node *pn = nd(N_IDENT);
                    pn->str = js_dup(tok.text);
                    tok_next();
                    if (tail) ND(tail)->next = (i32)(pn - nodes);
                    else head = (i32)(pn - nodes);
                    tail = (i32)(pn - nodes);
                }
                if (!accept_op(OP_COMMA))
                    break;
            }
            expect_op(OP_RPAREN);
            f->list = head;
            f->a = (i32)(parse_block_body() - nodes);
            return f;
        }
        Node *n = nd(N_IDENT);
        n->str = js_dup(tok.text);
        tok_next();
        return n;
    }
    if (accept_op(OP_LPAREN)) {
        Node *n = parse_assign();
        while (accept_op(OP_COMMA))
            n = parse_assign();
        expect_op(OP_RPAREN);
        return n;
    }
    if (accept_op(OP_LBRACKET)) {
        Node *arr = nd(N_ARRAY);
        int head = NNIL, tail = NNIL;
        while (tok.kind != TK_EOF && !(tok.kind == TK_PUNC &&
                                       tok.op == OP_RBRACKET)) {
            Node *item = parse_assign();
            if (tail) ND(tail)->next = (i32)(item - nodes);
            else head = (i32)(item - nodes);
            tail = (i32)(item - nodes);
            if (!accept_op(OP_COMMA))
                break;
        }
        expect_op(OP_RBRACKET);
        arr->list = head;
        return arr;
    }
    if (accept_op(OP_LBRACE)) {
        Node *obj = nd(N_OBJECT);
        int head = NNIL, tail = NNIL;
        while (tok.kind != TK_EOF && !(tok.kind == TK_PUNC &&
                                       tok.op == OP_RBRACE)) {
            char key[192];
            key[0] = 0;
            if (tok.kind == TK_ID || tok.kind == TK_STR || tok.kind == TK_NUM) {
                if (tok.kind == TK_NUM) {
                    char tmp[24];
                    int k = 0;
                    i64 v = tok.num;
                    char rev[24];
                    int rn = 0;
                    if (!v) rev[rn++] = '0';
                    while (v) { rev[rn++] = (char)('0' + (int)(v % 10)); v /= 10; }
                    while (rn) tmp[k++] = rev[--rn];
                    tmp[k] = 0;
                    for (int i = 0; i <= k; i++) key[i] = tmp[i];
                } else {
                    int i = 0;
                    while (tok.text[i] && i < 191) {
                        key[i] = tok.text[i];
                        i++;
                    }
                    key[i] = 0;
                }
                tok_next();
            } else {
                break;
            }
            if (!expect_op(OP_COLON))
                break;
            Node *val = parse_assign();
            Node *prop = nd(N_PROP);
            prop->str = js_dup(key);
            prop->a = (i32)(val - nodes);
            if (tail) ND(tail)->next = (i32)(prop - nodes);
            else head = (i32)(prop - nodes);
            tail = (i32)(prop - nodes);
            if (!accept_op(OP_COMMA))
                break;
        }
        expect_op(OP_RBRACE);
        obj->list = head;
        return obj;
    }
    js_fail("syntax error: expected an expression");
    return nd(N_UNDEF);
}

static Node *parse_postfix(void)
{
    Node *n = parse_primary();
    for (;;) {
        if (accept_op(OP_DOT)) {
            if (tok.kind != TK_ID) {
                js_fail("syntax error: expected a property name");
                return n;
            }
            Node *m = nd(N_MEMBER);
            m->a = (i32)(n - nodes);
            m->str = js_dup(tok.text);
            tok_next();
            n = m;
        } else if (accept_op(OP_LBRACKET)) {
            Node *idx = parse_assign();
            expect_op(OP_RBRACKET);
            Node *m = nd(N_INDEX);
            m->a = (i32)(n - nodes);
            m->b = (i32)(idx - nodes);
            n = m;
        } else if (accept_op(OP_LPAREN)) {
            Node *call = nd(N_CALL);
            call->a = (i32)(n - nodes);
            int head = NNIL, tail = NNIL;
            while (tok.kind != TK_EOF && !(tok.kind == TK_PUNC &&
                                           tok.op == OP_RPAREN)) {
                Node *arg = parse_assign();
                if (tail) ND(tail)->next = (i32)(arg - nodes);
                else head = (i32)(arg - nodes);
                tail = (i32)(arg - nodes);
                if (!accept_op(OP_COMMA))
                    break;
            }
            expect_op(OP_RPAREN);
            call->list = head;
            n = call;
        } else if (tok.kind == TK_PUNC &&
                   (tok.op == OP_INC || tok.op == OP_DEC)) {
            Node *u = nd(N_UPDATE);
            u->op = (u8)tok.op;
            u->a = (i32)(n - nodes);
            u->b = 0;                       /* postfix */
            tok_next();
            n = u;
        } else {
            break;
        }
    }
    return n;
}

static Node *parse_unary(void)
{
    if (tok.kind == TK_PUNC &&
        (tok.op == OP_NOT || tok.op == OP_SUB || tok.op == OP_ADD ||
         tok.op == OP_INC || tok.op == OP_DEC)) {
        int op = tok.op;
        tok_next();
        Node *u = nd(N_UN);
        u->op = (u8)op;
        u->a = (i32)(parse_unary() - nodes);
        return u;
    }
    if (kw_is("typeof")) {
        tok_next();
        Node *u = nd(N_UN);
        u->op = OP_TYPEOF;
        u->a = (i32)(parse_unary() - nodes);
        return u;
    }
    if (kw_is("new")) {
        tok_next();
        Node *callee = parse_postfix();
        Node *nw = nd(N_NEW);
        if (ND(callee - nodes)->type == N_CALL) {
            nw->a = ND(callee - nodes)->a;
            nw->list = ND(callee - nodes)->list;
        } else {
            nw->a = (i32)(callee - nodes);
        }
        return nw;
    }
    return parse_postfix();
}

static int bin_prec(int op)
{
    switch (op) {
    case OP_OR: return 1;
    case OP_AND: return 2;
    case OP_BOR: return 3;
    case OP_BXOR: return 4;
    case OP_BAND: return 5;
    case OP_EQ: case OP_NE: case OP_SEQ: case OP_SNE: return 6;
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: return 7;
    case OP_SHL: case OP_SHR: return 8;
    case OP_ADD: case OP_SUB: return 9;
    case OP_MUL: case OP_DIV: case OP_MOD: return 10;
    default: return 0;
    }
}

static Node *parse_bin(int minprec)
{
    Node *left = parse_unary();
    for (;;) {
        int pr = tok.kind == TK_PUNC ? bin_prec(tok.op) : 0;
        if (pr < minprec || pr == 0)
            break;
        int op = tok.op;
        tok_next();
        Node *right = parse_bin(pr + 1);
        Node *b = nd(N_BIN);
        b->op = (u8)op;
        b->a = (i32)(left - nodes);
        b->b = (i32)(right - nodes);
        left = b;
    }
    return left;
}

static Node *parse_cond(void)
{
    Node *c = parse_bin(1);
    if (accept_op(OP_QUESTION)) {
        Node *n = nd(N_COND);
        n->a = (i32)(c - nodes);
        n->b = (i32)(parse_assign() - nodes);
        expect_op(OP_COLON);
        n->c = (i32)(parse_assign() - nodes);
        return n;
    }
    return c;
}

static Node *parse_assign(void)
{
    Node *left = parse_cond();
    int op = tok.kind == TK_PUNC ? tok.op : OP_NONE;
    if (op == OP_ASSIGN || op == OP_ADD_A || op == OP_SUB_A ||
        op == OP_MUL_A || op == OP_DIV_A || op == OP_MOD_A) {
        tok_next();
        Node *n = nd(N_ASSIGN);
        n->op = (u8)op;
        n->a = (i32)(left - nodes);
        n->b = (i32)(parse_assign() - nodes);
        return n;
    }
    return left;
}

static Node *parse_expr(void)
{
    Node *left = parse_assign();
    while (accept_op(OP_COMMA)) {
        Node *s = nd(N_SEQ);
        s->a = (i32)(left - nodes);
        s->b = (i32)(parse_assign() - nodes);
        left = s;
    }
    return left;
}

static Node *parse_var(void)
{
    Node *v = nd(N_VAR);
    int head = NNIL, tail = NNIL;
    for (;;) {
        if (tok.kind != TK_ID) {
            js_fail("syntax error: expected a variable name");
            break;
        }
        Node *d = nd(N_DECL);
        d->str = js_dup(tok.text);
        tok_next();
        if (accept_op(OP_ASSIGN))
            d->a = (i32)(parse_assign() - nodes);
        if (tail) ND(tail)->next = (i32)(d - nodes);
        else head = (i32)(d - nodes);
        tail = (i32)(d - nodes);
        if (!accept_op(OP_COMMA))
            break;
    }
    v->list = head;
    return v;
}

static Node *parse_block_body(void)
{
    Node *b = nd(N_BLOCK);
    if (!expect_op(OP_LBRACE))
        return b;
    int head = NNIL, tail = NNIL;
    while (tok.kind != TK_EOF &&
           !(tok.kind == TK_PUNC && tok.op == OP_RBRACE)) {
        Node *st = parse_stmt();
        if (st->type == N_NONE)
            continue;
        if (tail) ND(tail)->next = (i32)(st - nodes);
        else head = (i32)(st - nodes);
        tail = (i32)(st - nodes);
        if (js_failed)
            break;
    }
    expect_op(OP_RBRACE);
    b->list = head;
    return b;
}

static Node *parse_stmt(void)
{
    if (tok.kind == TK_PUNC && tok.op == OP_LBRACE)
        return parse_block_body();
    if (accept_op(OP_SEMI))
        return nd(N_EMPTY);

    if (kw_is("var") || kw_is("let") || kw_is("const")) {
        tok_next();
        Node *v = parse_var();
        accept_op(OP_SEMI);
        return v;
    }
    if (kw_is("function")) {
        tok_next();
        Node *f = nd(N_FUNC);
        if (tok.kind == TK_ID) {
            f->str = js_dup(tok.text);
            tok_next();
        }
        expect_op(OP_LPAREN);
        int head = NNIL, tail = NNIL;
        while (tok.kind != TK_EOF && !(tok.kind == TK_PUNC &&
                                       tok.op == OP_RPAREN)) {
            if (tok.kind == TK_ID) {
                Node *pn = nd(N_IDENT);
                pn->str = js_dup(tok.text);
                tok_next();
                if (tail) ND(tail)->next = node_used - 1;
                else head = node_used - 1;
                tail = node_used - 1;
            }
            if (!accept_op(OP_COMMA))
                break;
        }
        expect_op(OP_RPAREN);
        f->list = head;
        f->a = (i32)(parse_block_body() - nodes);
        Node *wrap = nd(N_VAR);       /* reuse the statement list path */
        wrap->type = N_FUNC;
        ND(wrap - nodes)->type = N_FUNC;
        return f;
    }
    if (kw_is("if")) {
        tok_next();
        expect_op(OP_LPAREN);
        Node *n = nd(N_IF);
        n->a = (i32)(parse_expr() - nodes);
        expect_op(OP_RPAREN);
        n->b = (i32)(parse_stmt() - nodes);
        if (kw_is("else")) {
            tok_next();
            n->c = (i32)(parse_stmt() - nodes);
        }
        return n;
    }
    if (kw_is("while")) {
        tok_next();
        expect_op(OP_LPAREN);
        Node *n = nd(N_WHILE);
        n->a = (i32)(parse_expr() - nodes);
        expect_op(OP_RPAREN);
        n->b = (i32)(parse_stmt() - nodes);
        return n;
    }
    if (kw_is("do")) {
        tok_next();
        Node *n = nd(N_DO);
        n->b = (i32)(parse_stmt() - nodes);
        if (!kw_is("while")) {
            js_fail("syntax error: do needs while");
            return n;
        }
        tok_next();
        expect_op(OP_LPAREN);
        n->a = (i32)(parse_expr() - nodes);
        expect_op(OP_RPAREN);
        accept_op(OP_SEMI);
        return n;
    }
    if (kw_is("for")) {
        tok_next();
        expect_op(OP_LPAREN);
        Node *n = nd(N_FOR);
        if (tok.kind == TK_PUNC && tok.op == OP_SEMI) {
            tok_next();
        } else if (kw_is("var") || kw_is("let") || kw_is("const")) {
            tok_next();
            n->a = (i32)(parse_var() - nodes);
            accept_op(OP_SEMI);
        } else {
            n->a = (i32)(parse_expr() - nodes);
            expect_op(OP_SEMI);
        }
        if (!(tok.kind == TK_PUNC && tok.op == OP_SEMI))
            n->b = (i32)(parse_expr() - nodes);
        expect_op(OP_SEMI);
        if (!(tok.kind == TK_PUNC && tok.op == OP_RPAREN))
            n->c = (i32)(parse_expr() - nodes);
        expect_op(OP_RPAREN);
        n->d = (i32)(parse_stmt() - nodes);
        return n;
    }
    if (kw_is("return")) {
        tok_next();
        Node *n = nd(N_RETURN);
        if (!(tok.kind == TK_PUNC && (tok.op == OP_SEMI || tok.op == OP_RBRACE)) &&
            tok.kind != TK_EOF)
            n->a = (i32)(parse_expr() - nodes);
        accept_op(OP_SEMI);
        return n;
    }
    if (kw_is("break")) {
        tok_next();
        accept_op(OP_SEMI);
        return nd(N_BREAK);
    }
    if (kw_is("continue")) {
        tok_next();
        accept_op(OP_SEMI);
        return nd(N_CONTINUE);
    }

    Node *n = nd(N_EXPR);
    n->a = (i32)(parse_expr() - nodes);
    accept_op(OP_SEMI);
    return n;
}

/* ------------------------------------------------------------------------- */
/*  Coercion                                                                 */
/* ------------------------------------------------------------------------- */
static JsVal call_value(JsVal fn, JsVal thisv, JsVal *args, int argc);
static i64 to_num(JsVal v);
static JsVal to_strv(JsVal v);
static int truthy(JsVal v);

static i64 parse_i64(const char *s, int len)
{
    i64 v = 0;
    int i = 0, neg = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i < len && (s[i] == '-' || s[i] == '+')) {
        neg = s[i] == '-';
        i++;
    }
    int base = 10;
    if (i + 1 < len && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        base = 16;
        i += 2;
    }
    for (; i < len; i++) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (d >= base)
            break;
        v = v * base + d;
    }
    return neg ? -v : v;
}

static i64 to_num(JsVal v)
{
    switch (v.t) {
    case JV_NUM: return v.u.n;
    case JV_BOOL: return v.u.b ? 1 : 0;
    case JV_NULL: return 0;
    case JV_UNDEF: return 0;
    case JV_STR:
        return v.u.s ? parse_i64(v.u.s->s, v.u.s->len) : 0;
    default:
        return 0;
    }
}

static int truthy(JsVal v)
{
    switch (v.t) {
    case JV_UNDEF: case JV_NULL: return 0;
    case JV_BOOL: return v.u.b != 0;
    case JV_NUM: return v.u.n != 0;
    case JV_STR: return v.u.s && v.u.s->len > 0;
    default: return 1;
    }
}

static char *i64_text(i64 v, char *buf)
{
    char tmp[24];
    int n = 0;
    unsigned long long u;
    int neg = v < 0;
    if (neg)
        u = (unsigned long long)(-(v + 1)) + 1ull;
    else
        u = (unsigned long long)v;
    if (!u)
        tmp[n++] = '0';
    while (u) {
        tmp[n++] = (char)('0' + (int)(u % 10));
        u /= 10;
    }
    int i = 0;
    if (neg)
        buf[i++] = '-';
    while (n)
        buf[i++] = tmp[--n];
    buf[i] = 0;
    return buf;
}

static JsVal to_strv(JsVal v)
{
    char buf[24];
    switch (v.t) {
    case JV_STR: return v;
    case JV_NUM: return v_str(i64_text(v.u.n, buf));
    case JV_BOOL: return v_str(v.u.b ? "true" : "false");
    case JV_NULL: return v_str("null");
    case JV_UNDEF: return v_str("undefined");
    default: break;
    }
    if (!v.u.o)
        return v_str("null");
    JsObj *o = v.u.o;
    if (o->kind == KJ_ARRAY) {
        int total = 1;
        for (int i = 0; i < o->arr_len; i++) {
            JsVal e = get_index(v, i);
            if (e.t == JV_STR && e.u.s)
                total += e.u.s->len + 1;
            else
                total += 8;
        }
        char *s = (char *)js_alloc((u32)total);
        if (!s)
            return v_str("");
        int n = 0;
        for (int i = 0; i < o->arr_len; i++) {
            JsVal e = get_index(v, i);
            JsVal es = to_strv(e);
            if (es.t == JV_STR && es.u.s) {
                for (int k = 0; k < es.u.s->len; k++)
                    s[n++] = es.u.s->s[k];
            }
            if (i + 1 < o->arr_len)
                s[n++] = ',';
        }
        s[n] = 0;
        return v_str_len(s, n);
    }
    if (o->kind == KJ_FUNC)
        return v_str("function");
    js_dup("");                    /* keep the arena warm for tiny objects */
    return v_str("[object Object]");
}

/* String concatenation without a quadratic copy: find both lengths first. */
static JsVal concat_str(JsVal a, JsVal b)
{
    JsVal as = to_strv(a);
    JsVal bs = to_strv(b);
    int la = as.t == JV_STR && as.u.s ? as.u.s->len : 0;
    int lb = bs.t == JV_STR && bs.u.s ? bs.u.s->len : 0;
    char *s = (char *)js_alloc((u32)(la + lb + 1));
    if (!s)
        return v_str("");
    if (la)
        memcpy(s, as.u.s->s, (size_t)la);
    if (lb)
        memcpy(s + la, bs.u.s->s, (size_t)lb);
    s[la + lb] = 0;
    return v_str_len(s, la + lb);
}

/* ------------------------------------------------------------------------- */
/*  Natives                                                                  */
/* ------------------------------------------------------------------------- */
static JsVal mk_native(const char *name, JsNative fn)
{
    JsObj *o = mk_obj(KJ_NATIVE);
    if (!o)
        return v_undef();
    o->native = fn;
    if (name)
        raw_set(o, "name", v_str(name));
    return v_obj(o);
}

static JsVal arg(JsVal *args, int argc, int i)
{
    return i < argc ? args[i] : v_undef();
}

/* ---- console ------------------------------------------------------------ */
static JsVal n_log(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    char line[256];
    int n = 0;
    for (int i = 0; i < argc; i++) {
        JsVal s = to_strv(args[i]);
        if (i && n < 250)
            line[n++] = ' ';
        if (s.t == JV_STR && s.u.s) {
            for (int k = 0; k < s.u.s->len && n < 250; k++)
                line[n++] = s.u.s->s[k];
        }
    }
    line[n] = 0;
    serial_write("js: ");
    serial_write(line);
    serial_write("\r\n");
    return v_undef();
}

/* ---- string methods ----------------------------------------------------- */
static JsVal str_arg(JsVal v, int i, JsVal *args, int argc, const char **out, int *len)
{
    (void)v;
    JsVal s = to_strv(arg(args, argc, i));
    if (s.t != JV_STR || !s.u.s) {
        *out = "";
        *len = 0;
        return v_undef();
    }
    *out = s.u.s->s;
    *len = s.u.s->len;
    return s;
}

static JsVal n_s_charat(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    i64 i = to_num(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s || i < 0 || i >= s.u.s->len)
        return v_str("");
    return v_str_len(s.u.s->s + i, 1);
}

static JsVal n_s_indexof(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    if (s.t != JV_STR || !s.u.s)
        return v_num(-1);
    JsVal a = to_strv(arg(args, argc, 0));
    if (a.t != JV_STR || !a.u.s)
        return v_num(-1);
    for (int i = 0; i + a.u.s->len <= s.u.s->len; i++)
        if (memcmp(s.u.s->s + i, a.u.s->s, (size_t)a.u.s->len) == 0)
            return v_num(i);
    return v_num(-1);
}

static JsVal n_s_substr(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    if (s.t != JV_STR || !s.u.s)
        return v_str("");
    i64 start = to_num(arg(args, argc, 0));
    i64 end = argc > 1 ? to_num(args[1]) : s.u.s->len;
    if (start < 0) start = 0;
    if (end > s.u.s->len) end = s.u.s->len;
    if (end < start) end = start;
    return v_str_len(s.u.s->s + start, (int)(end - start));
}

static JsVal n_s_slice(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    if (s.t != JV_STR || !s.u.s)
        return v_str("");
    i64 start = to_num(arg(args, argc, 0));
    i64 end = argc > 1 ? to_num(args[1]) : s.u.s->len;
    int len = s.u.s->len;
    if (start < 0) start += len;
    if (end < 0) end += len;
    if (start < 0) start = 0;
    if (end > len) end = len;
    if (end < start) end = start;
    return v_str_len(s.u.s->s + start, (int)(end - start));
}

static JsVal n_s_case(JsVal thisv, JsVal *args, int argc, int upper)
{
    (void)args; (void)argc;
    JsVal s = to_strv(thisv);
    if (s.t != JV_STR || !s.u.s)
        return v_str("");
    char *p = (char *)js_alloc((u32)s.u.s->len + 1);
    if (!p)
        return v_str("");
    for (int i = 0; i < s.u.s->len; i++) {
        char c = s.u.s->s[i];
        if (upper && c >= 'a' && c <= 'z') c = (char)(c - 32);
        else if (!upper && c >= 'A' && c <= 'Z') c = (char)(c + 32);
        p[i] = c;
    }
    p[s.u.s->len] = 0;
    return v_str_len(p, s.u.s->len);
}

static JsVal n_s_upper(JsVal t, JsVal *a, int c) { return n_s_case(t, a, c, 1); }
static JsVal n_s_lower(JsVal t, JsVal *a, int c) { return n_s_case(t, a, c, 0); }

static JsVal n_s_trim(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    JsVal s = to_strv(thisv);
    if (s.t != JV_STR || !s.u.s)
        return v_str("");
    int a = 0, b = s.u.s->len;
    while (a < b && (s.u.s->s[a] == ' ' || s.u.s->s[a] == '\t' ||
                     s.u.s->s[a] == '\n' || s.u.s->s[a] == '\r'))
        a++;
    while (b > a && (s.u.s->s[b - 1] == ' ' || s.u.s->s[b - 1] == '\t' ||
                     s.u.s->s[b - 1] == '\n' || s.u.s->s[b - 1] == '\r'))
        b--;
    return v_str_len(s.u.s->s + a, b - a);
}

static JsVal n_s_split(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    JsVal sep = to_strv(arg(args, argc, 0));
    JsObj *arr = mk_obj(KJ_ARRAY);
    JsVal av = v_obj(arr);
    if (!arr || s.t != JV_STR || !s.u.s)
        return av;
    if (sep.t != JV_STR || !sep.u.s || sep.u.s->len == 0) {
        for (int i = 0; i < s.u.s->len; i++)
            set_index(av, i, v_str_len(s.u.s->s + i, 1));
        return av;
    }
    int start = 0, idx = 0;
    for (int i = 0; i + sep.u.s->len <= s.u.s->len; ) {
        if (memcmp(s.u.s->s + i, sep.u.s->s, (size_t)sep.u.s->len) == 0) {
            set_index(av, idx++, v_str_len(s.u.s->s + start, i - start));
            i += sep.u.s->len;
            start = i;
        } else {
            i++;
        }
    }
    set_index(av, idx++, v_str_len(s.u.s->s + start, s.u.s->len - start));
    return av;
}

static JsVal n_s_includes(JsVal thisv, JsVal *args, int argc)
{
    JsVal r = n_s_indexof(thisv, args, argc);
    return v_bool(r.u.n >= 0);
}

static JsVal n_s_cmp_edge(JsVal thisv, JsVal *args, int argc, int end)
{
    JsVal s = to_strv(thisv);
    const char *p; int len;
    JsVal t = str_arg(thisv, 0, args, argc, &p, &len);
    if (s.t != JV_STR || !s.u.s || t.t != JV_STR || !t.u.s)
        return v_bool(0);
    if (len > s.u.s->len)
        return v_bool(0);
    if (end)
        return v_bool(memcmp(s.u.s->s + s.u.s->len - len, p, (size_t)len) == 0);
    return v_bool(memcmp(s.u.s->s, p, (size_t)len) == 0);
}

static JsVal n_s_startswith(JsVal t, JsVal *a, int c) { return n_s_cmp_edge(t, a, c, 0); }
static JsVal n_s_endswith(JsVal t, JsVal *a, int c) { return n_s_cmp_edge(t, a, c, 1); }

static JsVal n_s_replace(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    const char *p; int plen;
    JsVal a = str_arg(thisv, 0, args, argc, &p, &plen);
    const char *q; int qlen;
    JsVal b = str_arg(thisv, 1, args, argc, &q, &qlen);
    if (s.t != JV_STR || !s.u.s || a.t != JV_STR || b.t != JV_STR)
        return s;
    int at = -1;
    for (int i = 0; i + plen <= s.u.s->len; i++) {
        if (memcmp(s.u.s->s + i, p, (size_t)plen) == 0) {
            at = i;
            break;
        }
    }
    if (at < 0 || plen == 0)
        return s;
    int total = s.u.s->len - plen + qlen;
    char *r = (char *)js_alloc((u32)total + 1);
    if (!r)
        return s;
    int n = 0;
    for (int i = 0; i < at; i++)
        r[n++] = s.u.s->s[i];
    for (int i = 0; i < qlen; i++)
        r[n++] = q[i];
    for (int i = at + plen; i < s.u.s->len; i++)
        r[n++] = s.u.s->s[i];
    r[n] = 0;
    return v_str_len(r, n);
}

static JsVal n_s_repeat(JsVal thisv, JsVal *args, int argc)
{
    JsVal s = to_strv(thisv);
    i64 times = to_num(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s || times <= 0)
        return v_str("");
    if (times > 10000)
        times = 10000;
    int len = s.u.s->len * (int)times;
    char *p = (char *)js_alloc((u32)len + 1);
    if (!p)
        return v_str("");
    for (int i = 0; i < (int)times; i++)
        memcpy(p + i * s.u.s->len, s.u.s->s, (size_t)s.u.s->len);
    p[len] = 0;
    return v_str_len(p, len);
}

static JsVal n_identity(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    return thisv;
}

/* ---- array methods ------------------------------------------------------ */
static JsVal n_a_push(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_num(0);
    JsObj *a = thisv.u.o;
    for (int i = 0; i < argc; i++)
        set_index(thisv, a->arr_len, args[i]);
    return v_num(a->arr_len);
}

static JsVal n_a_pop(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_undef();
    JsObj *a = thisv.u.o;
    if (a->arr_len <= 0)
        return v_undef();
    a->arr_len--;
    char key[24];
    i64_text(a->arr_len, key);
    JsVal v = raw_get(a, key);
    return v;
}

static JsVal n_a_shift(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_undef();
    JsObj *a = thisv.u.o;
    if (a->arr_len <= 0)
        return v_undef();
    JsVal first = get_index(thisv, 0);
    for (int i = 1; i < a->arr_len; i++)
        set_index(thisv, i - 1, get_index(thisv, i));
    a->arr_len--;
    return first;
}

static JsVal n_a_unshift(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_num(0);
    JsObj *a = thisv.u.o;
    for (int i = a->arr_len - 1; i >= 0; i--)
        set_index(thisv, i + argc, get_index(thisv, i));
    for (int i = 0; i < argc; i++)
        set_index(thisv, i, args[i]);
    return v_num(a->arr_len);
}

static JsVal n_a_join(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_str("");
    JsVal sep = argc > 0 ? to_strv(args[0]) : v_str(",");
    const char *sp = (sep.t == JV_STR && sep.u.s) ? sep.u.s->s : ",";
    int sl = (sep.t == JV_STR && sep.u.s) ? sep.u.s->len : 1;
    JsObj *a = thisv.u.o;
    int total = 1;
    for (int i = 0; i < a->arr_len; i++) {
        JsVal e = to_strv(get_index(thisv, i));
        total += (e.t == JV_STR && e.u.s ? e.u.s->len : 0) + sl;
    }
    char *out = (char *)js_alloc((u32)total);
    if (!out)
        return v_str("");
    int n = 0;
    for (int i = 0; i < a->arr_len; i++) {
        JsVal e = to_strv(get_index(thisv, i));
        if (e.t == JV_STR && e.u.s)
            for (int k = 0; k < e.u.s->len; k++)
                out[n++] = e.u.s->s[k];
        if (i + 1 < a->arr_len)
            for (int k = 0; k < sl; k++)
                out[n++] = sp[k];
    }
    out[n] = 0;
    return v_str_len(out, n);
}

static JsVal n_a_indexof(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return v_num(-1);
    JsObj *a = thisv.u.o;
    JsVal want = arg(args, argc, 0);
    for (int i = 0; i < a->arr_len; i++) {
        JsVal e = get_index(thisv, i);
        if (e.t == want.t) {
            if (e.t == JV_STR && e.u.s && want.u.s) {
                if (strcmp(e.u.s->s, want.u.s->s) == 0)
                    return v_num(i);
            } else if (e.t == JV_OBJ) {
                if (e.u.o == want.u.o)
                    return v_num(i);
            } else if (e.u.n == want.u.n) {
                return v_num(i);
            }
        }
    }
    return v_num(-1);
}

static JsVal n_a_slice(JsVal thisv, JsVal *args, int argc)
{
    JsObj *r = mk_obj(KJ_ARRAY);
    JsVal rv = v_obj(r);
    if (!r || thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return rv;
    JsObj *a = thisv.u.o;
    i64 start = to_num(arg(args, argc, 0));
    i64 end = argc > 1 ? to_num(args[1]) : a->arr_len;
    if (start < 0) start += a->arr_len;
    if (end < 0) end += a->arr_len;
    if (start < 0) start = 0;
    if (end > a->arr_len) end = a->arr_len;
    int n = 0;
    for (i64 i = start; i < end; i++)
        set_index(rv, n++, get_index(thisv, i));
    return rv;
}

static JsVal n_a_reverse(JsVal thisv, JsVal *args, int argc)
{
    (void)args; (void)argc;
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY)
        return thisv;
    JsObj *a = thisv.u.o;
    for (int i = 0, j = a->arr_len - 1; i < j; i++, j--) {
        JsVal t = get_index(thisv, i);
        set_index(thisv, i, get_index(thisv, j));
        set_index(thisv, j, t);
    }
    return thisv;
}

static JsVal n_a_foreach(JsVal thisv, JsVal *args, int argc)
{
    if (thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY || argc < 1)
        return v_undef();
    JsObj *a = thisv.u.o;
    for (int i = 0; i < a->arr_len && !js_failed; i++) {
        JsVal av[3];
        av[0] = get_index(thisv, i);
        av[1] = v_num(i);
        av[2] = thisv;
        call_value(args[0], v_undef(), av, 3);
    }
    return v_undef();
}

static JsVal n_a_map(JsVal thisv, JsVal *args, int argc)
{
    JsObj *r = mk_obj(KJ_ARRAY);
    JsVal rv = v_obj(r);
    if (!r || thisv.t != JV_OBJ || thisv.u.o->kind != KJ_ARRAY || argc < 1)
        return rv;
    JsObj *a = thisv.u.o;
    for (int i = 0; i < a->arr_len && !js_failed; i++) {
        JsVal av[3];
        av[0] = get_index(thisv, i);
        av[1] = v_num(i);
        av[2] = thisv;
        set_index(rv, i, call_value(args[0], v_undef(), av, 3));
    }
    return rv;
}

/* ---- Math / JSON / globals ---------------------------------------------- */
static i64 iabs(i64 v) { return v < 0 ? -v : v; }

static i64 isqrt(i64 v)
{
    if (v <= 0)
        return 0;
    i64 x = v, y = (x + 1) / 2;
    for (int i = 0; i < 40 && y < x; i++) {
        x = y;
        y = (x + v / x) / 2;
    }
    return x;
}

static i64 ipow(i64 a, i64 b)
{
    if (b < 0)
        return 0;
    i64 r = 1;
    while (b-- > 0)
        r *= a;
    return r;
}

static JsVal n_math_abs(JsVal t, JsVal *a, int c) { (void)t; return v_num(iabs(to_num(arg(a,c,0)))); }
static JsVal n_math_floor(JsVal t, JsVal *a, int c) { (void)t; return v_num(to_num(arg(a,c,0))); }
static JsVal n_math_ceil(JsVal t, JsVal *a, int c) { (void)t; return v_num(to_num(arg(a,c,0))); }
static JsVal n_math_round(JsVal t, JsVal *a, int c) { (void)t; return v_num(to_num(arg(a,c,0))); }
static JsVal n_math_sqrt(JsVal t, JsVal *a, int c) { (void)t; return v_num(isqrt(to_num(arg(a,c,0)))); }

static JsVal n_math_pow(JsVal t, JsVal *a, int c)
{
    (void)t;
    return v_num(ipow(to_num(arg(a,c,0)), to_num(arg(a,c,1))));
}

static JsVal n_math_max(JsVal t, JsVal *a, int c)
{
    (void)t;
    i64 v = to_num(arg(a,c,0));
    for (int i = 1; i < c; i++) {
        i64 x = to_num(a[i]);
        if (x > v) v = x;
    }
    return v_num(v);
}

static JsVal n_math_min(JsVal t, JsVal *a, int c)
{
    (void)t;
    i64 v = to_num(arg(a,c,0));
    for (int i = 1; i < c; i++) {
        i64 x = to_num(a[i]);
        if (x < v) v = x;
    }
    return v_num(v);
}

static JsVal n_math_random(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    static u32 seed = 0x1234567u;
    seed = seed * 1664525u + 1013904223u;
    return v_num(seed % 1000000u);
}

static JsVal n_parseint(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal s = to_strv(arg(a, c, 0));
    if (s.t != JV_STR || !s.u.s)
        return v_num(0);
    return v_num(parse_i64(s.u.s->s, s.u.s->len));
}

static JsVal n_isnan(JsVal t, JsVal *a, int c)
{
    (void)t;
    JsVal v = arg(a, c, 0);
    if (v.t == JV_NUM)
        return v_bool(0);
    if (v.t == JV_STR && v.u.s) {
        int n = v.u.s->len;
        if (n == 0)
            return v_bool(1);
        int i = 0;
        if (v.u.s->s[0] == '-' || v.u.s->s[0] == '+')
            i = 1;
        for (; i < n; i++)
            if (v.u.s->s[i] < '0' || v.u.s->s[i] > '9')
                return v_bool(1);
        return v_bool(0);
    }
    return v_bool(1);
}

static void json_emit(JsVal v, char *out, int *n, int max, int depth);

static void json_str(const char *s, int len, char *out, int *n, int max)
{
    if (*n < max - 1) out[(*n)++] = '"';
    for (int i = 0; i < len && *n < max - 2; i++) {
        char c = s[i];
        if (c == '"' || c == '\\') {
            out[(*n)++] = '\\';
            out[(*n)++] = c;
        } else if (c == '\n') {
            out[(*n)++] = '\\';
            out[(*n)++] = 'n';
        } else if (c == '\t') {
            out[(*n)++] = '\\';
            out[(*n)++] = 't';
        } else {
            out[(*n)++] = c;
        }
    }
    if (*n < max - 1) out[(*n)++] = '"';
    out[*n] = 0;
}

static void json_emit(JsVal v, char *out, int *n, int max, int depth)
{
    if (*n >= max - 2 || depth > 8)
        return;
    switch (v.t) {
    case JV_NULL: case JV_UNDEF: {
        const char *s = v.t == JV_NULL ? "null" : "null";
        for (int i = 0; s[i]; i++)
            out[(*n)++] = s[i];
        out[*n] = 0;
        break;
    }
    case JV_BOOL: {
        const char *s = v.u.b ? "true" : "false";
        for (int i = 0; s[i]; i++)
            out[(*n)++] = s[i];
        out[*n] = 0;
        break;
    }
    case JV_NUM: {
        char b[24];
        i64_text(v.u.n, b);
        for (int i = 0; b[i] && *n < max - 1; i++)
            out[(*n)++] = b[i];
        out[*n] = 0;
        break;
    }
    case JV_STR:
        if (v.u.s)
            json_str(v.u.s->s, v.u.s->len, out, n, max);
        break;
    case JV_OBJ: {
        JsObj *o = v.u.o;
        if (!o)
            break;
        if (o->kind == KJ_ARRAY) {
            out[(*n)++] = '[';
            out[*n] = 0;
            for (int i = 0; i < o->arr_len; i++) {
                if (i) out[(*n)++] = ',';
                json_emit(get_index(v, i), out, n, max, depth + 1);
            }
            out[(*n)++] = ']';
            out[*n] = 0;
        } else {
            out[(*n)++] = '{';
            out[*n] = 0;
            JsProp *plist[128];
            int pn = 0;
            for (JsProp *p = o->props; p && pn < 128; p = p->next)
                plist[pn++] = p;
            int first = 1;
            for (int pi = pn - 1; pi >= 0 && *n < max - 2; pi--) {
                JsProp *p = plist[pi];
                if (!first) out[(*n)++] = ',';
                first = 0;
                json_str(p->name, (int)strlen(p->name), out, n, max);
                out[(*n)++] = ':';
                json_emit(p->val, out, n, max, depth + 1);
            }
            out[(*n)++] = '}';
            out[*n] = 0;
        }
        break;
    }
    default:
        break;
    }
}

static JsVal n_json_stringify(JsVal t, JsVal *a, int c)
{
    (void)t;
    char buf[2048];
    int n = 0;
    buf[0] = 0;
    json_emit(arg(a, c, 0), buf, &n, (int)sizeof(buf), 0);
    return v_str(buf);
}

/* ---- host state shared with the DOM section ---------------------------- */
static JsVal n_ws_send(JsVal thisv, JsVal *args, int argc);
static JsVal n_ws_close(JsVal thisv, JsVal *args, int argc);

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
    if (strcmp(name, "title") == 0)
        return dom_doc_title_get();
    if (strcmp(name, "readyState") == 0)
        return v_str("complete");
    if (strcmp(name, "visibilityState") == 0)
        return v_str("visible");
    if (strcmp(name, "hidden") == 0)
        return v_bool(0);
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

static JsVal n_elem_noop(JsVal t, JsVal *a, int c)
{
    (void)t; (void)a; (void)c;
    return v_undef();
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
    dom_append_value(parent, child);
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
    dom_insert_value(parent, child, before);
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



static JsVal get_prop(JsVal obj, const char *name)
{
    if (obj.t == JV_STR) {
        if (strcmp(name, "length") == 0)
            return v_num(obj.u.s ? obj.u.s->len : 0);
        if (strcmp(name, "charAt") == 0) return mk_native("charAt", n_s_charat);
        if (strcmp(name, "indexOf") == 0) return mk_native("indexOf", n_s_indexof);
        if (strcmp(name, "substring") == 0) return mk_native("substring", n_s_substr);
        if (strcmp(name, "substr") == 0) return mk_native("substr", n_s_substr);
        if (strcmp(name, "slice") == 0) return mk_native("slice", n_s_slice);
        if (strcmp(name, "toUpperCase") == 0) return mk_native("toUpperCase", n_s_upper);
        if (strcmp(name, "toLowerCase") == 0) return mk_native("toLowerCase", n_s_lower);
        if (strcmp(name, "trim") == 0) return mk_native("trim", n_s_trim);
        if (strcmp(name, "split") == 0) return mk_native("split", n_s_split);
        if (strcmp(name, "includes") == 0) return mk_native("includes", n_s_includes);
        if (strcmp(name, "startsWith") == 0) return mk_native("startsWith", n_s_startswith);
        if (strcmp(name, "endsWith") == 0) return mk_native("endsWith", n_s_endswith);
        if (strcmp(name, "replace") == 0) return mk_native("replace", n_s_replace);
        if (strcmp(name, "repeat") == 0) return mk_native("repeat", n_s_repeat);
        if (strcmp(name, "toString") == 0) return mk_native("toString", n_identity);
        if (strcmp(name, "valueOf") == 0) return mk_native("valueOf", n_identity);
        return v_undef();
    }
    if (obj.t != JV_OBJ || !obj.u.o)
        return v_undef();
    JsObj *o = obj.u.o;

    if (o->kind == KJ_ARRAY) {
        if (strcmp(name, "length") == 0)
            return v_num(o->arr_len);
        if (strcmp(name, "push") == 0) return mk_native("push", n_a_push);
        if (strcmp(name, "pop") == 0) return mk_native("pop", n_a_pop);
        if (strcmp(name, "shift") == 0) return mk_native("shift", n_a_shift);
        if (strcmp(name, "unshift") == 0) return mk_native("unshift", n_a_unshift);
        if (strcmp(name, "join") == 0) return mk_native("join", n_a_join);
        if (strcmp(name, "indexOf") == 0) return mk_native("indexOf", n_a_indexof);
        if (strcmp(name, "slice") == 0) return mk_native("slice", n_a_slice);
        if (strcmp(name, "reverse") == 0) return mk_native("reverse", n_a_reverse);
        if (strcmp(name, "forEach") == 0) return mk_native("forEach", n_a_foreach);
        if (strcmp(name, "map") == 0) return mk_native("map", n_a_map);
        if (strcmp(name, "toString") == 0) return mk_native("toString", n_identity);
    }

    if (o->kind == KJ_FUNC || o->kind == KJ_NATIVE) {
        if (strcmp(name, "length") == 0)
            return v_num(0);
    }

    if (o->kind == KJ_ELEMENT) {
        int handled = 0;
        JsVal r = dom_elem_get(o, name, &handled);
        if (handled)
            return r;
        JsProp *p = find_prop(o, name);
        return p ? p->val : v_undef();
    }

    if (o->kind == KJ_STYLE) {
        JsVal r = dom_style_get_prop(o, name);
        if (r.t != JV_UNDEF)
            return r;
        return v_str("");
    }

    if (o->kind == KJ_CLASSLIST)
        return dom_classlist_get(o, name);

    if (o->kind == KJ_DATASET)
        return dom_dataset_get(o, name);

    if (o->kind == KJ_WS) {
        if (strcmp(name, "readyState") == 0) {
            int st = ws_state();
            return v_num(st == WS_STATE_OPEN ? 1 :
                         st == WS_STATE_CLOSING ? 2 :
                         st == WS_STATE_CLOSED ? 3 : 0);
        }
        if (strcmp(name, "send") == 0) return mk_native("send", n_ws_send);
        if (strcmp(name, "close") == 0) return mk_native("close", n_ws_close);
    }

    if (o->kind == KJ_DOC) {
        int handled = 0;
        JsVal r = dom_doc_get(name, &handled);
        if (handled)
            return r;
    }

    if (o->kind == KJ_WINDOW) {
        int handled = 0;
        JsVal r = dom_window_get(name, &handled);
        if (handled)
            return r;
        JsVal pv = raw_get(o, name);
        if (pv.t != JV_UNDEF)
            return pv;
        if (globals) {
            JsVal gv = env_get(globals, name);
            if (gv.t != JV_UNDEF)
                return gv;
        }
        return v_undef();
    }

    JsProp *p = find_prop(o, name);
    if (p)
        return p->val;
    return v_undef();
}

static void set_prop(JsVal obj, const char *name, JsVal val)
{
    if (obj.t != JV_OBJ || !obj.u.o)
        return;
    JsObj *o = obj.u.o;
    if (o->kind == KJ_ELEMENT) {
        if (dom_elem_set(o, name, val))
            return;
        raw_set(o, name, val);
        return;
    }
    if (o->kind == KJ_STYLE) {
        dom_style_set_prop(o, name, val);
        return;
    }
    if (o->kind == KJ_DATASET) {
        dom_dataset_set(o, name, val);
        return;
    }
    if (o->kind == KJ_DOC) {
        dom_doc_set(name, val);
        if (strcmp(name, "title") == 0)
            return;
        raw_set(o, name, val);
        return;
    }
    if (o->kind == KJ_WINDOW) {
        dom_window_set(name, val);
        return;
    }
    raw_set(o, name, val);
}

static i64 key_to_index(const char *s) __attribute__((unused));
static i64 key_to_index(const char *s)
{
    if (!s || !s[0])
        return -1;
    i64 v = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

static JsVal get_index(JsVal obj, i64 idx)
{
    if (idx < 0)
        return v_undef();
    if (obj.t == JV_STR) {
        if (obj.u.s && idx < obj.u.s->len)
            return v_str_len(obj.u.s->s + idx, 1);
        return v_str("");
    }
    if (obj.t != JV_OBJ || !obj.u.o)
        return v_undef();
    char key[24];
    i64_text(idx, key);
    JsProp *p = find_prop(obj.u.o, key);
    return p ? p->val : v_undef();
}

static void set_index(JsVal obj, i64 idx, JsVal val)
{
    if (idx < 0 || obj.t != JV_OBJ || !obj.u.o)
        return;
    char key[24];
    i64_text(idx, key);
    raw_set(obj.u.o, key, val);
    if (obj.u.o->kind == KJ_ARRAY && idx >= obj.u.o->arr_len)
        obj.u.o->arr_len = (int)idx + 1;
}

/* ------------------------------------------------------------------------- */
/*  Evaluator                                                                */
/* ------------------------------------------------------------------------- */
static int js_flow;
static JsVal js_retval;
static JsVal js_this;
static int js_depth;

enum { FLOW_NONE = 0, FLOW_BREAK, FLOW_CONTINUE, FLOW_RETURN };

static JsVal eval(Node *n, JsEnv *env);
static void eval_list(int head, JsEnv *env);

static JsObj *make_function(Node *f, JsEnv *env)
{
    JsObj *o = mk_obj(KJ_FUNC);
    if (!o)
        return 0;
    o->fnode = f;
    o->env = env;
    if (f->str)
        raw_set(o, "name", v_str(f->str));
    return o;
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
        if (v.u.o && v.u.o->kind == KJ_FUNC)
            return "function";
        return "object";
    }
}

static int value_eq(JsVal a, JsVal b, int strict)
{
    if (a.t != b.t) {
        if (strict)
            return 0;
        if ((a.t == JV_NULL && b.t == JV_UNDEF) ||
            (a.t == JV_UNDEF && b.t == JV_NULL))
            return 1;
        if (a.t == JV_STR || b.t == JV_STR)
            return to_num(a) == to_num(b);
        if (a.t == JV_BOOL || b.t == JV_BOOL)
            return to_num(a) == to_num(b);
        return 0;
    }
    switch (a.t) {
    case JV_UNDEF: case JV_NULL: return 1;
    case JV_BOOL: return a.u.b == b.u.b;
    case JV_NUM: return a.u.n == b.u.n;
    case JV_STR:
        if (!a.u.s || !b.u.s)
            return a.u.s == b.u.s;
        return strcmp(a.u.s->s, b.u.s->s) == 0;
    default:
        return a.u.o == b.u.o;
    }
}

static JsVal assign_to(Node *t, JsEnv *env, JsVal val)
{
    if (!t || js_failed)
        return val;
    if (t->type == N_IDENT) {
        env_set(env, t->str, val);
        return val;
    }
    if (t->type == N_MEMBER) {
        JsVal obj = eval(ND(t->a), env);
        set_prop(obj, t->str, val);
        return val;
    }
    if (t->type == N_INDEX) {
        JsVal obj = eval(ND(t->a), env);
        JsVal idx = eval(ND(t->b), env);
        set_index(obj, to_num(idx), val);
        return val;
    }
    js_fail("invalid assignment target");
    return val;
}

static JsVal js_add(JsVal a, JsVal b)
{
    if (a.t == JV_STR || b.t == JV_STR)
        return concat_str(a, b);
    return v_num(to_num(a) + to_num(b));
}

static JsVal eval_bin(int op, JsVal a, JsVal b)
{
    switch (op) {
    case OP_ADD: return js_add(a, b);
    case OP_SUB: return v_num(to_num(a) - to_num(b));
    case OP_MUL: return v_num(to_num(a) * to_num(b));
    case OP_DIV: {
        i64 d = to_num(b);
        if (d == 0) {
            js_fail("division by zero");
            return v_undef();
        }
        return v_num(to_num(a) / d);
    }
    case OP_MOD: {
        i64 d = to_num(b);
        if (d == 0) {
            js_fail("division by zero");
            return v_undef();
        }
        return v_num(to_num(a) % d);
    }
    case OP_EQ: return v_bool(value_eq(a, b, 0));
    case OP_NE: return v_bool(!value_eq(a, b, 0));
    case OP_SEQ: return v_bool(value_eq(a, b, 1));
    case OP_SNE: return v_bool(!value_eq(a, b, 1));
    case OP_LT: case OP_LE: case OP_GT: case OP_GE: {
        int r;
        if (a.t == JV_STR && b.t == JV_STR && a.u.s && b.u.s)
            r = strcmp(a.u.s->s, b.u.s->s);
        else {
            i64 x = to_num(a), y = to_num(b);
            r = x < y ? -1 : (x > y ? 1 : 0);
        }
        if (op == OP_LT) return v_bool(r < 0);
        if (op == OP_LE) return v_bool(r <= 0);
        if (op == OP_GT) return v_bool(r > 0);
        return v_bool(r >= 0);
    }
    case OP_AND: return v_bool(truthy(a) && truthy(b));
    case OP_OR: return v_bool(truthy(a) || truthy(b));
    case OP_BAND: return v_num(to_num(a) & to_num(b));
    case OP_BOR: return v_num(to_num(a) | to_num(b));
    case OP_BXOR: return v_num(to_num(a) ^ to_num(b));
    case OP_SHL: return v_num(to_num(a) << (to_num(b) & 63));
    case OP_SHR: return v_num(to_num(a) >> (to_num(b) & 63));
    default: return v_undef();
    }
}

static JsVal call_value(JsVal fn, JsVal thisv, JsVal *args, int argc)
{
    if (js_failed)
        return v_undef();
    if (fn.t != JV_OBJ || !fn.u.o) {
        js_fail("value is not a function");
        return v_undef();
    }
    JsObj *o = fn.u.o;
    if (o->kind == KJ_NATIVE) {
        if (!o->native)
            return v_undef();
        return o->native(thisv, args, argc);
    }
    if (o->kind != KJ_FUNC || !o->fnode) {
        js_fail("value is not a function");
        return v_undef();
    }
    Node *f = o->fnode;
    if (js_depth > 64) {
        js_fail("call stack is too deep");
        return v_undef();
    }
    JsVal saved_this = js_this;
    js_this = thisv;
    js_depth++;

    JsEnv *e = env_new(o->env);
    int pi = 0;
    for (int p = f->list; p && pi < argc; p = ND(p)->next) {
        Node *pn = ND(p);
        if (pn->type == N_IDENT)
            env_define(e, pn->str, args[pi]);
        pi++;
    }
    /* Named function expressions can refer to themselves. */
    if (f->str)
        env_define(e, f->str, fn);

    int saved_flow = js_flow;
    js_flow = FLOW_NONE;
    JsVal result = v_undef();
    Node *body = ND(f->a);
    if (body && body->type == N_BLOCK) {
        eval_list(body->list, e);
        if (js_flow == FLOW_RETURN)
            result = js_retval;
        js_flow = saved_flow;
        js_retval = v_undef();
    }

    js_depth--;
    js_this = saved_this;
    return result;
}

static JsVal eval(Node *n, JsEnv *env)
{
    if (!n || js_failed)
        return v_undef();
    if (++js_depth > 128) {
        js_fail("expression is too deep");
        js_depth--;
        return v_undef();
    }
    JsVal r = v_undef();

    switch (n->type) {
    case N_NUM:
        r = v_num(n->num);
        break;
    case N_STR:
        r = v_str(n->str ? n->str : "");
        break;
    case N_TRUE:
        r = v_bool(1);
        break;
    case N_FALSE:
        r = v_bool(0);
        break;
    case N_NULL:
        r = v_null();
        break;
    case N_UNDEF:
        r = v_undef();
        break;
    case N_THIS:
        r = js_this;
        break;
    case N_IDENT:
        r = env_get(env, n->str);
        break;
    case N_ARRAY: {
        JsObj *a = mk_obj(KJ_ARRAY);
        JsVal av = v_obj(a);
        int i = 0;
        for (int p = n->list; p; p = ND(p)->next) {
            set_index(av, i++, eval(ND(p), env));
            if (js_failed)
                break;
        }
        r = av;
        break;
    }
    case N_OBJECT: {
        JsObj *o = mk_obj(KJ_PLAIN);
        for (int p = n->list; p; p = ND(p)->next) {
            Node *prop = ND(p);
            if (prop->type == N_PROP)
                raw_set(o, prop->str, eval(ND(prop->a), env));
            if (js_failed)
                break;
        }
        r = v_obj(o);
        break;
    }
    case N_FUNC:
        r = v_obj(make_function(n, env));
        break;
    case N_MEMBER: {
        JsVal obj = eval(ND(n->a), env);
        r = get_prop(obj, n->str);
        break;
    }
    case N_INDEX: {
        JsVal obj = eval(ND(n->a), env);
        JsVal idx = eval(ND(n->b), env);
        r = get_index(obj, to_num(idx));
        break;
    }
    case N_CALL: {
        Node *callee = ND(n->a);
        JsVal thisv = v_undef();
        JsVal fn;
        if (callee->type == N_MEMBER) {
            thisv = eval(ND(callee->a), env);
            fn = get_prop(thisv, callee->str);
        } else {
            fn = eval(callee, env);
        }
        JsVal args[8];
        int argc = 0;
        for (int p = n->list; p && argc < 8; p = ND(p)->next)
            args[argc++] = eval(ND(p), env);
        if (!js_failed)
            r = call_value(fn, thisv, args, argc);
        break;
    }
    case N_NEW: {
        JsVal fn = eval(ND(n->a), env);
        JsVal args[8];
        int argc = 0;
        for (int p = n->list; p && argc < 8; p = ND(p)->next)
            args[argc++] = eval(ND(p), env);
        if (!js_failed) {
            JsVal made = call_value(fn, v_null(), args, argc);
            if (made.t == JV_OBJ)
                r = made;
            else if (fn.t == JV_OBJ && fn.u.o->kind == KJ_FUNC) {
                JsObj *o = mk_obj(KJ_PLAIN);
                r = v_obj(o);
            }
        }
        break;
    }
    case N_ASSIGN: {
        JsVal rhs = eval(ND(n->b), env);
        if (n->op != OP_ASSIGN) {
            Node *target = ND(n->a);
            JsVal oldv;
            if (target->type == N_IDENT) {
                oldv = env_get(env, target->str);
            } else if (target->type == N_MEMBER) {
                oldv = get_prop(eval(ND(target->a), env), target->str);
            } else if (target->type == N_INDEX) {
                oldv = get_index(eval(ND(target->a), env),
                                 to_num(eval(ND(target->b), env)));
            } else {
                oldv = v_undef();
            }
            int op = n->op == OP_ADD_A ? OP_ADD : n->op == OP_SUB_A ? OP_SUB :
                     n->op == OP_MUL_A ? OP_MUL : n->op == OP_DIV_A ? OP_DIV
                                                                   : OP_MOD;
            rhs = eval_bin(op, oldv, rhs);
        }
        r = assign_to(ND(n->a), env, rhs);
        break;
    }
    case N_BIN:
        r = eval_bin(n->op, eval(ND(n->a), env), eval(ND(n->b), env));
        break;
    case N_UN: {
        if (n->op == OP_TYPEOF) {
            r = v_str(type_name(eval(ND(n->a), env)));
            break;
        }
        if (n->op == OP_INC || n->op == OP_DEC) {
            Node *t = ND(n->a);
            JsVal oldv;
            if (t->type == N_IDENT)
                oldv = env_get(env, t->str);
            else if (t->type == N_MEMBER)
                oldv = get_prop(eval(ND(t->a), env), t->str);
            else
                oldv = v_undef();
            JsVal nv = v_num(to_num(oldv) + (n->op == OP_INC ? 1 : -1));
            r = assign_to(t, env, nv);
            break;
        }
        JsVal v = eval(ND(n->a), env);
        if (n->op == OP_NOT) r = v_bool(!truthy(v));
        else if (n->op == OP_SUB) r = v_num(-to_num(v));
        else if (n->op == OP_ADD) r = v_num(to_num(v));
        else if (n->op == OP_BXOR) r = v_num(~to_num(v));
        else r = v;
        break;
    }
    case N_UPDATE: {
        Node *t = ND(n->a);
        JsVal oldv;
        if (t->type == N_IDENT)
            oldv = env_get(env, t->str);
        else if (t->type == N_MEMBER)
            oldv = get_prop(eval(ND(t->a), env), t->str);
        else if (t->type == N_INDEX)
            oldv = get_index(eval(ND(t->a), env), to_num(eval(ND(t->b), env)));
        else
            oldv = v_undef();
        JsVal nv = v_num(to_num(oldv) + (n->op == OP_INC ? 1 : -1));
        assign_to(t, env, nv);
        r = oldv;
        break;
    }
    case N_COND:
        r = truthy(eval(ND(n->a), env)) ? eval(ND(n->b), env)
                                        : eval(ND(n->c), env);
        break;
    case N_SEQ:
        eval(ND(n->a), env);
        r = eval(ND(n->b), env);
        break;
    case N_VAR:
        for (int p = n->list; p && !js_failed; p = ND(p)->next) {
            Node *d = ND(p);
            JsVal v = d->a ? eval(ND(d->a), env) : v_undef();
            if (!js_failed)
                env_define(env, d->str, v);
        }
        break;
    case N_BLOCK:
        /* Blocks run in the enclosing environment: 'var' is function
           scoped, and a new environment per block would leak one for every
           iteration of every loop. */
        eval_list(n->list, env);
        break;
    case N_EXPR:
        r = eval(ND(n->a), env);
        break;
    case N_IF:
        if (truthy(eval(ND(n->a), env)))
            eval(ND(n->b), env);
        else if (n->c)
            eval(ND(n->c), env);
        break;
    case N_WHILE: {
        int guard = 0;
        while (!js_failed && truthy(eval(ND(n->a), env))) {
            eval(ND(n->b), env);
            if (js_flow == FLOW_BREAK) { js_flow = FLOW_NONE; break; }
            if (js_flow == FLOW_CONTINUE) js_flow = FLOW_NONE;
            if (js_flow == FLOW_RETURN) break;
            if (++guard > 1000000) {
                js_fail("loop does not end");
                break;
            }
        }
        break;
    }
    case N_DO: {
        int guard = 0;
        do {
            eval(ND(n->b), env);
            if (js_flow == FLOW_BREAK) { js_flow = FLOW_NONE; break; }
            if (js_flow == FLOW_CONTINUE) js_flow = FLOW_NONE;
            if (js_flow == FLOW_RETURN) break;
            if (++guard > 1000000) {
                js_fail("loop does not end");
                break;
            }
        } while (!js_failed && truthy(eval(ND(n->a), env)));
        break;
    }
    case N_FOR: {
        JsEnv *fe = env_new(env);
        if (n->a)
            eval(ND(n->a), fe);
        int guard = 0;
        while (!js_failed && (!n->b || truthy(eval(ND(n->b), fe)))) {
            eval(ND(n->d), fe);
            if (js_flow == FLOW_BREAK) { js_flow = FLOW_NONE; break; }
            if (js_flow == FLOW_CONTINUE) js_flow = FLOW_NONE;
            if (js_flow == FLOW_RETURN) break;
            if (n->c)
                eval(ND(n->c), fe);
            if (++guard > 1000000) {
                js_fail("loop does not end");
                break;
            }
        }
        break;
    }
    case N_RETURN:
        js_retval = n->a ? eval(ND(n->a), env) : v_undef();
        js_flow = FLOW_RETURN;
        break;
    case N_BREAK:
        js_flow = FLOW_BREAK;
        break;
    case N_CONTINUE:
        js_flow = FLOW_CONTINUE;
        break;
    case N_EMPTY:
    default:
        break;
    }

    js_depth--;
    return r;
}

static void eval_list(int head, JsEnv *env)
{
    /* Function declarations are hoisted inside their block. */
    for (int p = head; p && !js_failed; p = ND(p)->next) {
        Node *n = ND(p);
        if (n->type == N_FUNC && n->str)
            env_define(env, n->str, v_obj(make_function(n, env)));
        if (n->type == N_FUNC && !n->str)
            eval(n, env);
    }
    for (int p = head; p && !js_failed; p = ND(p)->next) {
        Node *n = ND(p);
        if (n->type == N_FUNC)
            continue;
        eval(n, env);
        if (js_flow == FLOW_BREAK || js_flow == FLOW_CONTINUE ||
            js_flow == FLOW_RETURN)
            break;
    }
}

/* ------------------------------------------------------------------------- */
/*  Host objects: timers, DOM, WebSocket                                     */
/* ------------------------------------------------------------------------- */
#define JS_TIMER_MAX 12

typedef struct {
    int used;
    int id;
    u64 at;
    u32 every;
    JsVal fn;
    int argc;
    JsVal args[4];
} JsTimer;

static JsTimer timers[JS_TIMER_MAX];
static int timer_next = 1;
static u64 timer_now;

static JsObj *ws_obj;
static int ws_seen_open;
static int ws_seen_error;
static int js_in_pump;

/* ---- timers ------------------------------------------------------------- */
static JsVal n_set_timer(JsVal thisv, JsVal *args, int argc, int every)
{
    (void)thisv;
    JsVal fn = arg(args, argc, 0);
    if (fn.t != JV_OBJ)
        return v_num(0);
    for (int i = 0; i < JS_TIMER_MAX; i++) {
        if (timers[i].used)
            continue;
        timers[i].used = 1;
        timers[i].id = timer_next++;
        timers[i].every = every ? (u32)to_num(arg(args, argc, 1)) : 0;
        if (timers[i].every == 0 && every)
            timers[i].every = 16;
        timers[i].at = timer_ms() + (u32)to_num(arg(args, argc, 1));
        timers[i].fn = fn;
        timers[i].argc = 0;
        for (int k = 2; k < argc && k < 6; k++)
            timers[i].args[timers[i].argc++] = args[k];
        return v_num(timers[i].id);
    }
    return v_num(0);
}

static JsVal n_set_timeout(JsVal t, JsVal *a, int c)
{
    return n_set_timer(t, a, c, 0);
}

static JsVal n_set_interval(JsVal t, JsVal *a, int c)
{
    return n_set_timer(t, a, c, 1);
}

static JsVal n_clear_timer(JsVal t, JsVal *a, int c)
{
    (void)t;
    int id = (int)to_num(arg(a, c, 0));
    for (int i = 0; i < JS_TIMER_MAX; i++)
        if (timers[i].used && timers[i].id == id)
            timers[i].used = 0;
    return v_undef();
}

/* ---- WebSocket ---------------------------------------------------------- */
static JsVal n_ws_send(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal s = to_strv(arg(args, argc, 0));
    if (s.t != JV_STR || !s.u.s)
        return v_undef();
    ws_send_text(s.u.s->s, s.u.s->len);
    return v_undef();
}

static JsVal n_ws_close(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv; (void)args; (void)argc;
    ws_close();
    return v_undef();
}

static JsVal n_ws_constructor(JsVal thisv, JsVal *args, int argc)
{
    (void)thisv;
    JsVal url = to_strv(arg(args, argc, 0));
    JsObj *o = mk_obj(KJ_WS);
    JsVal ov = v_obj(o);
    raw_set(o, "url", url);
    ws_seen_open = 0;
    ws_seen_error = 0;
    if (url.t != JV_STR || !url.u.s || ws_open(url.u.s->s) != 0) {
        raw_set(o, "error", v_str(ws_error()));
        ws_seen_error = 1;
    }
    ws_obj = o;
    return ov;
}

/* ------------------------------------------------------------------------- */
/*  Globals                                                                  */
/* ------------------------------------------------------------------------- */
static JsVal mk_fn_obj(const char *name, JsNative fn, const char *k1, JsNative n1,
                       const char *k2, JsNative n2, const char *k3, JsNative n3)
{
    JsObj *o = mk_obj(KJ_PLAIN);
    if (!o)
        return v_undef();
    raw_set(o, "name", v_str(name));
    if (k1) raw_set(o, k1, mk_native(k1, n1));
    if (k2) raw_set(o, k2, mk_native(k2, n2));
    if (k3) raw_set(o, k3, mk_native(k3, n3));
    return v_obj(o);
}

/* Split the page URL into the pieces scripts read from location.*. */
static void install_location(JsEnv *g)
{
    const char *u = js_page_url;
    const char *p = u;
    int secure = 0;
    if (u[0] == 'h' && u[4] == 's') {
        secure = 1;
        p += 8;                       /* https:// */
    } else if (u[0] == 'h') {
        p += 7;                       /* http:// */
    }

    int hostlen = 0;
    while (p[hostlen] && p[hostlen] != '/' && p[hostlen] != ':')
        hostlen++;
    int portlen = 0;
    const char *port = p + hostlen;
    if (*port == ':') {
        port++;
        while (port[portlen] && port[portlen] != '/')
            portlen++;
    }
    const char *path = port + portlen;
    if (*path != '/')
        path = "/";

    char host[96], hostname[96], pathname[160];
    int n = 0;
    for (int i = 0; i < hostlen && n < 95; i++)
        hostname[n++] = p[i];
    hostname[n] = 0;
    int k = 0;
    for (int i = 0; i < n; i++)
        host[k++] = hostname[i];
    if (portlen && k < 94) {
        host[k++] = ':';
        for (int i = 0; i < portlen && k < 95; i++)
            host[k++] = port[i];
    }
    host[k] = 0;

    n = 0;
    while (path[n] && n < 159) {
        pathname[n] = path[n];
        n++;
    }
    pathname[n] = 0;

    JsObj *loc = mk_obj(KJ_PLAIN);
    if (!loc)
        return;
    raw_set(loc, "href", v_str(u));
    raw_set(loc, "protocol", v_str(secure ? "https:" : "http:"));
    raw_set(loc, "host", v_str(host));
    raw_set(loc, "hostname", v_str(hostname));
    raw_set(loc, "pathname", v_str(pathname));
    raw_set(loc, "search", v_str(""));
    raw_set(loc, "hash", v_str(""));
    env_define(g, "location", v_obj(loc));
}

static void install_globals(JsEnv *g)
{
    install_location(g);
    JsObj *console = mk_obj(KJ_PLAIN);
    raw_set(console, "log", mk_native("log", n_log));
    raw_set(console, "info", mk_native("info", n_log));
    raw_set(console, "warn", mk_native("warn", n_log));
    raw_set(console, "error", mk_native("error", n_log));
    env_define(g, "console", v_obj(console));

    JsVal math = mk_fn_obj("Math", 0, 0, 0, 0, 0, 0, 0);
    raw_set(math.u.o, "abs", mk_native("abs", n_math_abs));
    raw_set(math.u.o, "floor", mk_native("floor", n_math_floor));
    raw_set(math.u.o, "ceil", mk_native("ceil", n_math_ceil));
    raw_set(math.u.o, "round", mk_native("round", n_math_round));
    raw_set(math.u.o, "sqrt", mk_native("sqrt", n_math_sqrt));
    raw_set(math.u.o, "pow", mk_native("pow", n_math_pow));
    raw_set(math.u.o, "max", mk_native("max", n_math_max));
    raw_set(math.u.o, "min", mk_native("min", n_math_min));
    raw_set(math.u.o, "random", mk_native("random", n_math_random));
    env_define(g, "Math", math);

    JsObj *json = mk_obj(KJ_PLAIN);
    raw_set(json, "stringify", mk_native("stringify", n_json_stringify));
    env_define(g, "JSON", v_obj(json));

    dom_doc_obj = mk_obj(KJ_DOC);
    if (dom_doc_obj)
        dom_doc_obj->index = 0;
    env_define(g, "document", dom_doc_obj ? v_obj(dom_doc_obj) : v_null());

    JsObj *ws = mk_obj(KJ_NATIVE);
    ws->native = n_ws_constructor;
    ws->tag = 1;
    raw_set(ws, "name", v_str("WebSocket"));
    env_define(g, "WebSocket", v_obj(ws));

    env_define(g, "setTimeout", mk_native("setTimeout", n_set_timeout));
    env_define(g, "setInterval", mk_native("setInterval", n_set_interval));
    env_define(g, "clearTimeout", mk_native("clearTimeout", n_clear_timer));
    env_define(g, "clearInterval", mk_native("clearInterval", n_clear_timer));
    env_define(g, "parseInt", mk_native("parseInt", n_parseint));
    env_define(g, "parseFloat", mk_native("parseFloat", n_parseint));
    env_define(g, "isNaN", mk_native("isNaN", n_isnan));
    env_define(g, "print", mk_native("print", n_log));
    env_define(g, "NaN", v_num(0));
    env_define(g, "Infinity", v_num(0));

    /* The window shares the page's globals; DOM events dispatch to it and
       document.* methods can resolve back through it. */
    dom_win_obj = mk_obj(KJ_WINDOW);
    env_define(g, "window", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "self", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "globalThis", dom_win_obj ? v_obj(dom_win_obj) : v_null());
    env_define(g, "addEventListener", mk_native("addEventListener", n_elem_add_event));
    env_define(g, "removeEventListener", mk_native("removeEventListener", n_elem_remove_event));
    env_define(g, "dispatchEvent", mk_native("dispatchEvent", n_elem_dispatch_event));
}

/* ------------------------------------------------------------------------- */
/*  Public API                                                               */
/* ------------------------------------------------------------------------- */
void js_reset(void)
{
    js_used = 0;
    node_used = 1;
    js_failed = 0;
    js_error[0] = 0;
    js_flow = FLOW_NONE;
    js_retval = v_undef();
    js_this = v_undef();
    js_depth = 0;
    listeners = 0;
    memset(dom_cache, 0, sizeof(dom_cache));
    dom_doc_obj = 0;
    dom_win_obj = 0;
    dom_focus_node = 0;
    ws_obj = 0;
    ws_seen_open = 0;
    ws_seen_error = 0;
    timer_next = 1;
    timer_now = timer_ms();
    for (int i = 0; i < JS_TIMER_MAX; i++)
        timers[i].used = 0;
    ws_close();
    globals = env_new(0);
    if (globals)
        install_globals(globals);
}

void js_load(const char *src, int len, const char *url)
{
    js_reset();
    int n = 0;
    if (url)
        while (url[n] && n < (int)sizeof(js_page_url) - 1) {
            js_page_url[n] = url[n];
            n++;
        }
    js_page_url[n] = 0;

    if (!src || len <= 0)
        return;

    p_src = src;
    p_len = len;
    p_pos = 0;
    tok_next();

    /* Top-level statements form a block list. */
    int head = NNIL, tail = NNIL;
    while (tok.kind != TK_EOF && !js_failed) {
        Node *st = parse_stmt();
        if (st->type == N_NONE)
            continue;
        if (tail) ND(tail)->next = (i32)(st - nodes);
        else head = (i32)(st - nodes);
        tail = (i32)(st - nodes);
    }

    if (!js_failed)
        eval_list(head, globals);

    if (!js_failed)
        dispatch_event(0, "DOMContentLoaded", 1);
    if (!js_failed)
        dispatch_event(-1, "load", 0);

    if (js_failed) {
        serial_write("js: error: ");
        serial_write(js_err());
        serial_write("\r\n");
    } else {
        serial_write("js: script ok\r\n");
    }
}

void js_pump(void)
{
    if (js_in_pump || js_failed || !globals)
        return;
    js_in_pump = 1;
    timer_now = timer_ms();

    for (int i = 0; i < JS_TIMER_MAX; i++) {
        JsTimer *t = &timers[i];
        if (!t->used || timer_now < t->at)
            continue;
        JsVal fn = t->fn;
        JsVal args[4];
        int argc = t->argc;
        for (int k = 0; k < argc; k++)
            args[k] = t->args[k];
        if (t->every) {
            t->at = timer_now + t->every;
        } else {
            t->used = 0;
        }
        call_value(fn, v_null(), args, argc);
        if (js_failed)
            break;
    }

    if (!js_failed && ws_obj) {
        if (!ws_seen_open && ws_state() == WS_STATE_OPEN) {
            ws_seen_open = 1;
            JsVal h = raw_get(ws_obj, "onopen");
            if (h.t == JV_OBJ) {
                JsVal ev = v_obj(mk_obj(KJ_PLAIN));
                call_value(h, ws_obj ? v_obj(ws_obj) : v_undef(), &ev, 1);
            }
        }
        for (int guard = 0; guard < 4 && !js_failed; guard++) {
            char buf[1024];
            int len = 0;
            int ev = ws_event(buf, sizeof(buf), &len);
            if (ev == WS_EVENT_NONE)
                break;
            if (ev == WS_EVENT_TEXT || ev == WS_EVENT_BINARY) {
                JsObj *e = mk_obj(KJ_PLAIN);
                raw_set(e, "data", v_str_len(buf, len > 0 ? len : 0));
                raw_set(e, "type", v_str(ev == WS_EVENT_TEXT ? "message"
                                                            : "binary"));
                JsVal target = v_obj(ws_obj);
                raw_set(e, "target", target);
                JsVal h = raw_get(ws_obj, ev == WS_EVENT_TEXT ? "onmessage"
                                                              : "onmessage");
                if (h.t == JV_OBJ)
                    call_value(h, target, (JsVal[]){ v_obj(e) }, 1);
                if (ev == WS_EVENT_BINARY)
                    break;
            } else if (ev == WS_EVENT_CLOSE) {
                JsVal h = raw_get(ws_obj, "onclose");
                if (h.t == JV_OBJ)
                    call_value(h, v_obj(ws_obj),
                               (JsVal[]){ v_obj(mk_obj(KJ_PLAIN)) }, 1);
                ws_obj = 0;
                break;
            } else if (ev == WS_EVENT_ERROR) {
                ws_seen_error = 1;
                JsVal h = raw_get(ws_obj, "onerror");
                if (h.t == JV_OBJ)
                    call_value(h, v_obj(ws_obj),
                               (JsVal[]){ v_obj(mk_obj(KJ_PLAIN)) }, 1);
                ws_obj = 0;
                break;
            }
        }
        if (ws_obj && ws_state() == WS_STATE_CLOSED && ws_seen_open) {
            JsVal h = raw_get(ws_obj, "onclose");
            if (h.t == JV_OBJ)
                call_value(h, v_obj(ws_obj),
                           (JsVal[]){ v_obj(mk_obj(KJ_PLAIN)) }, 1);
            ws_obj = 0;
        }
    }

    js_in_pump = 0;
}

int js_active(void)
{
    return globals != 0 && !js_failed;
}

const char *js_error_text(void)
{
    return js_err();
}

void js_dom_click(int field_index)
{
    int node = html_dom_field_node(field_index);
    if (node < 0)
        return;
    dom_focus_node = node;
    dispatch_event(node, "click", 1);
}

void js_dom_input(int field_index, const char *value)
{
    int node = html_dom_field_node(field_index);
    if (node < 0)
        return;
    if (value)
        html_dom_set_value(node, value);
    dispatch_event(node, "input", 1);
    dispatch_event(node, "change", 1);
}

void js_dom_submit(int field_index)
{
    int node = html_dom_field_node(field_index);
    if (node < 0)
        return;
    for (int p = node; p > 0; p = html_dom_parent(p))
        if (dom_streq(html_dom_tag(p), "form")) {
            node = p;
            break;
        }
    dispatch_event(node, "submit", 1);
}

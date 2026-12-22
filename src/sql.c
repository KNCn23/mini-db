/* SQL front end: a hand-written lexer and a recursive-descent parser.
 *
 *   stmt    := CREATE TABLE name '(' name type [PRIMARY KEY] {',' ...} ')'
 *            | INSERT INTO name VALUES row {',' row}
 *            | [EXPLAIN] SELECT ('*' | COUNT '(' '*' ')' | name {',' name})
 *              FROM name [WHERE or] [LIMIT int]
 *            | [EXPLAIN] DELETE FROM name [WHERE or]
 *            | [EXPLAIN] UPDATE name SET name '=' operand {',' ...} [WHERE or]
 *            | (BEGIN | COMMIT | ROLLBACK) [TRANSACTION]
 *   or      := and {OR and}
 *   and     := not {AND not}
 *   not     := NOT not | '(' or ')' | operand cmp operand
 *   operand := name | int | string
 *
 * The first error is recorded and turns the current token into TK_ERROR for good.
 * Nothing accepts that token, so every rule and loop runs out by itself.
 */
#include "minidb.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---- arena: everything a statement needs, freed in one go ---- */

struct ArenaBlock {
    ArenaBlock *next;
    size_t used, cap;
    max_align_t data[];
};

void *arena_alloc(Arena *a, size_t n) {
    n = (n + sizeof(max_align_t) - 1) / sizeof(max_align_t) * sizeof(max_align_t);
    if (!a->head || a->head->cap - a->head->used < n) {
        size_t cap = n > 16384 ? n : 16384;
        ArenaBlock *b = calloc(1, sizeof *b + cap);
        if (!b) {
            fprintf(stderr, "out of memory\n");
            abort();
        }
        b->cap = cap;
        b->next = a->head;
        a->head = b;
    }
    void *r = (char *)a->head->data + a->head->used;
    a->head->used += n;
    return r;
}

void arena_free(Arena *a) {
    while (a->head) {
        ArenaBlock *b = a->head;
        a->head = b->next;
        free(b);
    }
}

/* ---- lexer ---- */

typedef enum {
    TK_ERROR, TK_END, TK_NAME, TK_INT, TK_STR, TK_LP, TK_RP, TK_COMMA, TK_STAR, TK_SEMI,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE
} Tok;

enum { MAX_NODES = 1000, MAX_NESTING = 200 }; /* bounds recursion in parser and evaluator */

typedef struct {
    Arena *a;
    const char *pos;
    Tok tok;
    const char *start;  /* source text of the current token */
    size_t len;
    const char *name;   /* TK_NAME, lower-cased */
    Value val;          /* TK_INT, TK_STR */
    int nodes, nesting;
    char *err;
    size_t errlen;
    bool failed;
} Parser;

static void fail(Parser *p, const char *fmt, ...) {
    if (p->failed) return;
    p->failed = true;
    p->tok = TK_ERROR;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err, p->errlen, fmt, ap);
    va_end(ap);
}

static void unexpected(Parser *p, const char *wanted) {
    if (p->tok == TK_END) fail(p, "syntax error: expected %s at end of input", wanted);
    else fail(p, "syntax error: expected %s near '%.*s'", wanted, (int)(p->len > 40 ? 40 : p->len), p->start);
}

static const char *skip_blank(const char *s) {
    for (;;) {
        while (isspace((unsigned char)*s)) s++;
        if (s[0] != '-' || s[1] != '-') return s;
        while (*s && *s != '\n') s++;
    }
}

static void lex_int(Parser *p) {
    const char *s = p->pos;
    bool neg = *s == '-';
    uint64_t v = 0, max = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    if (neg) s++;
    for (; isdigit((unsigned char)*s); s++) {
        unsigned digit = (unsigned)(*s - '0');
        if (v > (max - digit) / 10) {
            fail(p, "integer out of range");
            return;
        }
        v = v * 10 + digit;
    }
    if (isalpha((unsigned char)*s) || *s == '_' || *s == '.') {
        fail(p, "syntax error: malformed number near '%.*s'", (int)(s - p->pos + 1), p->pos);
        return;
    }
    p->tok = TK_INT;
    p->val = (Value){.type = T_INT, .i = !neg ? (int64_t)v : v == max ? INT64_MIN : -(int64_t)v};
    p->pos = s;
}

static void lex_string(Parser *p) {
    const char *s = p->pos + 1;
    size_t n = 0;
    for (const char *q = s;; q++, n++) {
        if (!*q) {
            fail(p, "syntax error: unterminated string");
            return;
        }
        if (*q == '\'' && *++q != '\'') break;
    }
    char *buf = arena_alloc(p->a, n + 1);
    for (size_t i = 0; i < n; i++, s++) {
        buf[i] = *s;
        if (*s == '\'') s++;
    }
    p->tok = TK_STR;
    p->val = (Value){.type = T_TEXT, .s = buf, .len = n};
    p->pos = s + 1;
}

static void next(Parser *p) {
    if (p->failed) return;
    const char *s = p->pos = p->start = skip_blank(p->pos);
    int width = 1;
    if (!*s) {
        p->tok = TK_END;
        width = 0;
    } else if (isdigit((unsigned char)*s) || (*s == '-' && isdigit((unsigned char)s[1]))) {
        lex_int(p);
        width = 0;
    } else if (*s == '\'') {
        lex_string(p);
        width = 0;
    } else if (isalpha((unsigned char)*s) || *s == '_') {
        size_t n = 0;
        while (isalnum((unsigned char)s[n]) || s[n] == '_') n++;
        if (n > MAX_NAME) {
            fail(p, "name too long: '%.20s...'", s);
            return;
        }
        char *name = arena_alloc(p->a, n + 1);
        for (size_t i = 0; i < n; i++) name[i] = (char)tolower((unsigned char)s[i]);
        p->name = name;
        p->tok = TK_NAME;
        width = (int)n;
    } else {
        switch (*s) {
        case '(': p->tok = TK_LP; break;
        case ')': p->tok = TK_RP; break;
        case ',': p->tok = TK_COMMA; break;
        case '*': p->tok = TK_STAR; break;
        case ';': p->tok = TK_SEMI; break;
        case '=': p->tok = TK_EQ; break;
        case '<':
            p->tok = s[1] == '=' ? TK_LE : s[1] == '>' ? TK_NE : TK_LT;
            width = p->tok == TK_LT ? 1 : 2;
            break;
        case '>':
            p->tok = s[1] == '=' ? TK_GE : TK_GT;
            width = p->tok == TK_GT ? 1 : 2;
            break;
        case '!':
            if (s[1] == '=') {
                p->tok = TK_NE;
                width = 2;
                break;
            }
            /* fall through */
        default: fail(p, "syntax error: unexpected character '%c'", *s); return;
        }
    }
    p->pos += width;
    p->len = (size_t)(p->pos - p->start);
}

const char *sql_stmt_end(const char *s) {
    bool quoted = false;
    for (; *s; s++) {
        if (*s == '\'') quoted = !quoted; /* '' toggles twice */
        else if (quoted) continue;
        else if (*s == ';') return s + 1;
        else if (s[0] == '-' && s[1] == '-') {
            while (s[1] && s[1] != '\n') s++;
        }
    }
    return NULL;
}

/* ---- parser ---- */

static bool is_kw(const Parser *p, const char *kw) { return p->tok == TK_NAME && !strcmp(p->name, kw); }

static bool accept_kw(Parser *p, const char *kw) {
    if (!is_kw(p, kw)) return false;
    next(p);
    return true;
}

static void expect_kw(Parser *p, const char *kw, const char *shown) {
    if (!accept_kw(p, kw)) unexpected(p, shown);
}

static bool accept(Parser *p, Tok t) {
    if (p->tok != t) return false;
    next(p);
    return true;
}

static void expect(Parser *p, Tok t, const char *shown) {
    if (!accept(p, t)) unexpected(p, shown);
}

static const char *expect_name(Parser *p, const char *what) {
    static const char *const reserved[] = {"create", "table", "insert", "into", "values", "select",
                                           "from", "where", "limit", "and", "or", "not",
                                           "primary", "explain"};
    if (p->tok != TK_NAME) {
        unexpected(p, what);
        return "";
    }
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; i++)
        if (!strcmp(p->name, reserved[i])) unexpected(p, what);
    const char *name = p->name;
    next(p);
    return name;
}

static void parse_create(Parser *p, Stmt *st) {
    st->kind = S_CREATE;
    st->pk = -1;
    expect_kw(p, "table", "TABLE");
    st->table = expect_name(p, "a table name");
    expect(p, TK_LP, "'('");
    do {
        if (st->ncols == MAX_COLS) {
            fail(p, "too many columns, the limit is %d", MAX_COLS);
            return;
        }
        Column *c = &st->cols[st->ncols];
        const char *name = expect_name(p, "a column name");
        for (int i = 0; i < st->ncols; i++)
            if (!strcmp(st->cols[i].name, name)) fail(p, "duplicate column '%s'", name);
        memcpy(c->name, name, strlen(name) + 1);

        if (accept_kw(p, "int") || accept_kw(p, "integer")) c->type = T_INT;
        else if (accept_kw(p, "text")) c->type = T_TEXT;
        else unexpected(p, "a type (INT or TEXT)");

        if (accept_kw(p, "primary")) {
            expect_kw(p, "key", "KEY");
            if (st->pk >= 0) fail(p, "a table can have only one primary key");
            if (c->type != T_INT) fail(p, "the primary key must be an INT column");
            st->pk = st->ncols;
        }
        st->ncols++;
    } while (accept(p, TK_COMMA));
    expect(p, TK_RP, "',' or ')'");
}

static void parse_insert(Parser *p, Stmt *st) {
    st->kind = S_INSERT;
    expect_kw(p, "into", "INTO");
    st->table = expect_name(p, "a table name");
    expect_kw(p, "values", "VALUES");
    Row **tail = &st->rows;
    do {
        Row *r = *tail = arena_alloc(p->a, sizeof *r);
        tail = &r->next;
        expect(p, TK_LP, "'('");
        do {
            if (r->n == MAX_COLS) fail(p, "too many values, the limit is %d", MAX_COLS);
            if (p->tok != TK_INT && p->tok != TK_STR) {
                unexpected(p, "a value");
                return;
            }
            r->v[r->n++] = p->val;
            next(p);
        } while (accept(p, TK_COMMA));
        expect(p, TK_RP, "',' or ')'");
    } while (accept(p, TK_COMMA));
}

static Expr *node(Parser *p, ExprOp op, Expr *l, Expr *r) {
    if (++p->nodes > MAX_NODES) fail(p, "WHERE clause is too complex");
    Expr *e = arena_alloc(p->a, sizeof *e);
    e->op = op;
    e->l = l;
    e->r = r;
    return e;
}

static Expr *parse_operand(Parser *p) {
    Expr *e;
    if (p->tok == TK_INT || p->tok == TK_STR) {
        e = node(p, E_LIT, NULL, NULL);
        e->lit = p->val;
        next(p);
    } else {
        const char *name = expect_name(p, "a column or a value");
        e = node(p, E_COL, NULL, NULL);
        e->name = name;
    }
    return e;
}

static Expr *parse_or(Parser *p);

static Expr *parse_not(Parser *p) {
    if (++p->nesting > MAX_NESTING) fail(p, "WHERE clause is nested too deeply");
    Expr *e;
    if (accept_kw(p, "not")) {
        e = parse_not(p);
        e = node(p, E_NOT, e, NULL);
    } else if (accept(p, TK_LP)) {
        e = parse_or(p);
        expect(p, TK_RP, "')'");
    } else {
        Expr *l = parse_operand(p);
        if (p->tok < TK_EQ) unexpected(p, "a comparison operator");
        ExprOp op = (ExprOp)(E_EQ + (p->tok - TK_EQ)); /* both enums list them in one order */
        next(p);
        Expr *r = parse_operand(p);
        e = node(p, op, l, r);
    }
    p->nesting--;
    return e;
}

static Expr *parse_and(Parser *p) {
    Expr *e = parse_not(p);
    while (accept_kw(p, "and")) {
        Expr *r = parse_not(p);
        e = node(p, E_AND, e, r);
    }
    return e;
}

static Expr *parse_or(Parser *p) {
    Expr *e = parse_and(p);
    while (accept_kw(p, "or")) {
        Expr *r = parse_and(p);
        e = node(p, E_OR, e, r);
    }
    return e;
}

static void parse_select(Parser *p, Stmt *st) {
    st->kind = S_SELECT;
    st->limit = -1;
    if (accept(p, TK_STAR)) {
        st->star = true;
    } else {
        do {
            if (st->nsel == MAX_COLS) {
                fail(p, "too many columns, the limit is %d", MAX_COLS);
                return;
            }
            const char *name = expect_name(p, "a column name or '*'");
            if (st->nsel == 0 && !strcmp(name, "count") && accept(p, TK_LP)) {
                expect(p, TK_STAR, "'*'");
                expect(p, TK_RP, "')'");
                st->count = true;
                break;
            }
            st->sel[st->nsel++] = name;
        } while (accept(p, TK_COMMA));
    }
    expect_kw(p, "from", "FROM");
    st->table = expect_name(p, "a table name");
    if (accept_kw(p, "where")) st->where = parse_or(p);
    if (accept_kw(p, "limit")) {
        if (p->tok != TK_INT || p->val.i < 0) unexpected(p, "a non-negative integer");
        st->limit = p->val.i;
        next(p);
    }
}

static void parse_delete(Parser *p, Stmt *st) {
    st->kind = S_DELETE;
    expect_kw(p, "from", "FROM");
    st->table = expect_name(p, "a table name");
    if (accept_kw(p, "where")) st->where = parse_or(p);
}

static void parse_update(Parser *p, Stmt *st) {
    st->kind = S_UPDATE;
    st->table = expect_name(p, "a table name");
    expect_kw(p, "set", "SET");
    do {
        const char *name = expect_name(p, "a column name");
        for (int i = 0; i < st->nsel; i++)
            if (!strcmp(st->sel[i], name)) fail(p, "column '%s' is set twice", name);
        if (st->nsel == MAX_COLS) {
            fail(p, "too many columns, the limit is %d", MAX_COLS);
            return;
        }
        expect(p, TK_EQ, "'='");
        st->sel[st->nsel] = name;
        st->set[st->nsel++] = parse_operand(p);
    } while (accept(p, TK_COMMA));
    if (accept_kw(p, "where")) st->where = parse_or(p);
}

int sql_parse(Arena *a, const char **sql, Stmt *out, char *err, size_t errlen) {
    Parser p = {.a = a, .pos = *sql, .err = err, .errlen = errlen};
    memset(out, 0, sizeof *out);
    do next(&p);
    while (p.tok == TK_SEMI);
    if (p.tok == TK_END) return 0;

    if (accept_kw(&p, "create")) parse_create(&p, out);
    else if (accept_kw(&p, "insert")) parse_insert(&p, out);
    else if (is_kw(&p, "begin") || is_kw(&p, "commit") || is_kw(&p, "rollback")) {
        out->kind = p.name[0] == 'b' ? S_BEGIN : p.name[0] == 'c' ? S_COMMIT : S_ROLLBACK;
        next(&p);
        accept_kw(&p, "transaction");
    } else {
        out->explain = accept_kw(&p, "explain");
        if (accept_kw(&p, "select")) parse_select(&p, out);
        else if (accept_kw(&p, "delete")) parse_delete(&p, out);
        else if (accept_kw(&p, "update")) parse_update(&p, out);
        else unexpected(&p, out->explain ? "SELECT, UPDATE or DELETE" : "a statement");
    }
    /* Do not advance past ';': the next statement is not ours to lex yet. */
    if (p.tok != TK_SEMI && p.tok != TK_END) unexpected(&p, "';'");
    if (p.failed) return -1;
    *sql = p.pos;
    return 1;
}

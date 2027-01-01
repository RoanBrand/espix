/* SPDX-License-Identifier: MIT
 * Native terminal profile of Carlos Tangerino's mpBASIC. Keywords, lexical
 * rules, case folding, operator precedence and interpreter limits are adapted
 * from src/mpbasic.c (upstream 4d816b4). The value store, expression evaluator
 * and control-flow links below replace the MicroPython object/runtime APIs.
 */
#include "basic.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TOKEN_MAX 127
#define TEXT_MAX 255
#define NAME_LEN_MAX 47
#define NEST_MAX 25
#define EXPR_MAX 24
#define VARS_MAX 256
#define LABELS_MAX 1024
#define PROGRAM_TOKENS_MAX 32768
#ifndef BASIC_STEP_LIMIT
#define BASIC_STEP_LIMIT 1000000u
#endif
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define NONE ((uint32_t)-1)
// Keywords, and the two delimiters that end a statement.
enum {
    T_NONE = 0,
    T_PRINT, T_INPUT, T_IF, T_THEN, T_ELSE, T_ELSEIF, T_ENDIF, T_FOR, T_TO, T_STEP, T_NEXT, T_EXITFOR,
    T_GOTO, T_GOSUB, T_RETURN, T_END, T_EXIT, T_REM, T_WHEN, T_PUSH, T_POP, T_WAIT,
    T_AFTER, T_NOAFTER, T_READGATE, T_TRACEALL, T_NOTRACE, T_DECIMALPOINT, T_DIM,
    T_STRCPY, T_STRCMP, T_STRLEN, T_UCASE, T_LCASE, T_MID, T_STRCAT, T_STR, T_VAL,
    T_SETBIT, T_RESETBIT, T_TOGGLEBIT,
    T_NOT, T_AND, T_OR, T_XOR, T_MIN, T_MAX,
    T_ABS, T_SIN, T_COS, T_FLOOR, T_SQRT, T_LOG, T_LN,          // functions of one argument
    // Functions of no argument. The first six are in the order of the fields
    // of the tuple time.localtime() returns.
    T_YEAR, T_MONTH, T_DAY, T_HOUR, T_MINUTE, T_SECOND, T_CLOCK,
    T_UBOUND,                                                    // takes the name of an array
    T_WORD,                                                      // supplied by a module
    T_EOL, T_FINISHED,
};

typedef struct _keyword_t {
    char name[13];
    uint8_t tok;
} keyword_t;

// In alphabetical order: kw_lookup() does a binary search.
static const keyword_t keywords[] = {
    { "abs", T_ABS }, { "after", T_AFTER }, { "and", T_AND }, { "clock", T_CLOCK },
    { "cos", T_COS }, { "day", T_DAY }, { "decimalpoint", T_DECIMALPOINT },
    { "dim", T_DIM }, { "else", T_ELSE }, { "elseif", T_ELSEIF }, { "end", T_END }, { "endif", T_ENDIF }, { "exit", T_EXIT },
    { "exitfor", T_EXITFOR }, { "floor", T_FLOOR }, { "for", T_FOR }, { "gosub", T_GOSUB },
    { "goto", T_GOTO }, { "hour", T_HOUR }, { "if", T_IF }, { "input", T_INPUT },
    { "lcase", T_LCASE }, { "ln", T_LN }, { "log", T_LOG }, { "max", T_MAX },
    { "mid", T_MID }, { "min", T_MIN }, { "minute", T_MINUTE }, { "month", T_MONTH },
    { "next", T_NEXT }, { "noafter", T_NOAFTER }, { "not", T_NOT }, { "notrace", T_NOTRACE },
    { "or", T_OR }, { "pop", T_POP }, { "print", T_PRINT }, { "push", T_PUSH },
    { "readgate", T_READGATE }, { "rem", T_REM }, { "resetbit", T_RESETBIT },
    { "return", T_RETURN }, { "second", T_SECOND }, { "setbit", T_SETBIT }, { "sin", T_SIN },
    { "sqrt", T_SQRT }, { "step", T_STEP }, { "str", T_STR }, { "strcat", T_STRCAT },
    { "strcmp", T_STRCMP }, { "strcpy", T_STRCPY }, { "strlen", T_STRLEN }, { "then", T_THEN },
    { "to", T_TO }, { "togglebit", T_TOGGLEBIT }, { "traceall", T_TRACEALL },
    { "ubound", T_UBOUND }, { "ucase", T_UCASE }, { "val", T_VAL }, { "wait", T_WAIT }, { "when", T_WHEN },
    { "xor", T_XOR }, { "year", T_YEAR },
};

// Operators, from the one that binds least. The values are precedences.
enum {
    P_OR = 1, P_AND, P_NOT, P_REL, P_XOR, P_BOR, P_BAND, P_SHL, P_SHR, P_MIN, P_MAX,
    P_ADD, P_MUL, P_POW,
};


static inline char to_upper(char prev, char c) {
    unsigned char u = (unsigned char)c;
    if (u >= 'a' && u <= 'z') {
        return (char)(u - 32);
    }
    if ((unsigned char)prev == 0xc3 && u >= 0xa0 && u <= 0xbe && u != 0xb7) {
        return (char)(u - 32);
    }
    return c;
}

static inline char to_lower(char prev, char c) {
    unsigned char u = (unsigned char)c;
    if (u >= 'A' && u <= 'Z') {
        return (char)(u + 32);
    }
    if ((unsigned char)prev == 0xc3 && u >= 0x80 && u <= 0x9e && u != 0x97) {
        return (char)(u + 32);
    }
    return c;
}

static inline bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static inline bool is_alpha(char c) {
    c |= 0x20;
    return c >= 'a' && c <= 'z';
}

// Can a name start with this character? A letter, '_', or any character
// beyond ASCII.
static inline bool is_name_start(char c) {
    return is_alpha(c) || c == '_' || (unsigned char)c >= 0x80;
}

// The characters operators are made of.
static bool is_opchar(char c) {
    switch (c) {
        case '+': case '-': case '=': case '(': case ')': case '%': case '~': case '*':
        case '/': case '<': case '>': case '&': case '|': case ',': case '^': case ';':
            return true;
    }
    return false;
}

// The characters that end a number or a name.
static bool is_delim(char c) {
    return c == 0 || c == 0x1a || c == ' ' || c == '\t' || c == '\r' || c == '\n' || is_opchar(c);
}

size_t basic_label_length(const char *text) {
    if (!is_digit(*text)) return 0;
    const char *p = text + 1;
    for (;;) {
        if (is_delim(*p)) {
            /* In decimal notation an exponent sign belongs to the token. */
            bool exp_sign = (*p == '+' || *p == '-') && to_lower(0, p[-1]) == 'e'
                && is_digit(p[1]) && !(p - text > 1 && to_lower(0, text[1]) == 'x');
            if (!exp_sign) return (size_t)(p - text);
        }
        ++p;
    }
}

// Names are compared without regard to case.
static bool same_name(const char *a, const char *b, size_t len) {
    char pa = 0, pb = 0;
    for (size_t i = 0; i < len; i++) {
        if (to_upper(pa, a[i]) != to_upper(pb, b[i])) {
            return false;
        }
        pa = a[i];
        pb = b[i];
    }
    return true;
}

int basic_label_equal(const char *a, const char *b, size_t len) {
    return same_name(a, b, len);
}

static int kw_cmp(const char *s, size_t len, const char *kw) {
    for (size_t i = 0; i < len; i++) {
        char a = to_lower(0, s[i]), b = kw[i];
        if (b == 0) {
            return 1;
        }
        if (a != b) {
            return (unsigned char)a < (unsigned char)b ? -1 : 1;
        }
    }
    return kw[len] == 0 ? 0 : -1;
}

static uint8_t kw_lookup(const char *s, size_t len) {
    int lo = 0, hi = (int)COUNT(keywords) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = kw_cmp(s, len, keywords[mid].name);
        if (c == 0) {
            return keywords[mid].tok;
        }
        if (c < 0) {
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }
    return T_NONE;
}


enum {
    TK_NAME = 256, TK_NUMBER, TK_STRING, TK_LABEL,
    TK_LE, TK_GE, TK_NE, TK_SHL, TK_SHR,
    /* A THEN whose false edge evaluates the next condition of its own block. */
    TK_THEN_TO_ELSEIF,
};
/* ASCII punctuation uses a disjoint range, since the upstream keyword IDs
 * have small integer values that overlap printable characters. */
#define PUN(c) (512 + (c))

typedef struct {
    const char *start;
    uint32_t line, jump;
    uint16_t kind, len;
} Token;

typedef struct {
    bool real;
    union { int64_t i; double f; } u;
} Number;

typedef struct {
    bool string;
    union { Number num; char text[TEXT_MAX + 1]; } u;
} Value;

typedef struct { char name[NAME_LEN_MAX + 1]; Value value; } Var;
typedef struct { uint32_t body, end; size_t var; Number limit, step; } Loop;
typedef struct { uint32_t condition, exits; bool block; } IfGroup;

struct Basic {
    FILE *in, *out, *err;
    int (*reader)(void *, char *, size_t);
    void *reader_context;
    jmp_buf handler;
    uint32_t line, pc, count, cap;
    Token *tokens;
    Var *vars;
    size_t nvars, varcap;
    Value scratch[EXPR_MAX + 1];
    size_t depth;
    uint32_t calls[NEST_MAX];
    size_t ncalls, nloops;
    Loop loops[NEST_MAX];
};

static _Noreturn void fail(Basic *b, const char *message) {
    (void)fprintf(b->err, "line %lu: %s\n", (unsigned long)b->line, message);
    longjmp(b->handler, 1);
}

static void add_token(Basic *b, int kind, const char *start, size_t len) {
    if (b->count == b->cap) {
        if (b->count == PROGRAM_TOKENS_MAX) fail(b, "program token limit exceeded");
        uint32_t cap = b->cap ? b->cap * 2 : 32;
        Token *p = realloc(b->tokens, cap * sizeof(*p));
        if (!p) fail(b, "out of memory");
        b->tokens = p;
        b->cap = cap;
    }
    b->tokens[b->count++] = (Token){start, b->line, NONE, (uint16_t)kind, (uint16_t)len};
}

static void tokenize(Basic *b, const char *p) {
    bool first = true;
    if (!strncmp(p, "\xef\xbb\xbf", 3)) p += 3;  /* UTF-8 BOM */
    while (*p && *p != 0x1a) {
        if (*p == ' ' || *p == '\t') { ++p; continue; }
        if (*p == '\r' || *p == '\n') {
            add_token(b, T_EOL, p, 0);
            p += (*p == '\r' && p[1] == '\n') ? 2 : 1;
            ++b->line;
            first = true;
            continue;
        }
        const char *start = p++;
        char c = *start;
        int kind;
        if (is_opchar(c)) {
            kind = PUN(c);
            if (c == '<' && *p == '>') { ++p; kind = TK_NE; }
            else if (c == '<' && *p == '=') { ++p; kind = TK_LE; }
            else if (c == '>' && *p == '=') { ++p; kind = TK_GE; }
            else if (c == '<' && *p == '<') { ++p; kind = TK_SHL; }
            else if (c == '>' && *p == '>') { ++p; kind = TK_SHR; }
        } else if (c == '"') {
            size_t n = 0;
            while (*p != '"') {
                if (*p == 0 || *p == '\r' || *p == '\n' || *p == 0x1a)
                    fail(b, "missing string termination character");
                if (*p == '\\') {
                    char e = to_lower(0, *++p);
                    if (!e || !strchr("ntra\\\"", e)) fail(b, "invalid string escape");
                }
                ++p;
                if (++n > TOKEN_MAX) fail(b, "string literal too long");
            }
            ++p;
            kind = TK_STRING;
        } else if (is_digit(c)) {
            size_t len = basic_label_length(start);
            if (len > TOKEN_MAX) fail(b, "number too long");
            p = start + len;
            kind = first ? TK_LABEL : TK_NUMBER;
        } else if (is_name_start(c) || c == '$' || c == '@') {
            while (!is_delim(*p)) {
                if (++p - start > NAME_LEN_MAX) fail(b, "name too long");
            }
            kind = kw_lookup(start, (size_t)(p - start));
            if (kind == T_REM) {
                while (*p && *p != '\r' && *p != '\n' && *p != 0x1a) ++p;
                continue;
            }
            if (!kind) kind = TK_NAME;
        } else fail(b, "invalid token");
        add_token(b, kind, start, (size_t)(p - start));
        first = false;
    }
    add_token(b, T_EOL, p, 0);
    add_token(b, T_FINISHED, p, 0);
}

static bool equal_text(const Token *a, const Token *b) {
    return a->len == b->len && basic_label_equal(a->start, b->start, a->len);
}

static void close_if(Basic *b, IfGroup *g, uint32_t end) {
    if (g->condition != NONE) b->tokens[g->condition].jump = end;
    uint32_t i = g->exits;
    while (i != NONE) {
        uint32_t previous = b->tokens[i].jump;
        b->tokens[i].jump = end;
        i = previous;
    }
}

/* Resolve labels and structured branches before executing the first line.
 * Labels are destinations in original source order, not sorting keys. */
static void link_program(Basic *b) {
    size_t nlabels = 0;
    /* Reuse the token's jump field as a linked list for numeric labels. */
    uint32_t first_label = NONE;
    for (uint32_t i = 0; i < b->count; ++i) {
        Token *t = &b->tokens[i];
        if (t->kind != TK_LABEL) continue;
        b->line = t->line;
        if (++nlabels > LABELS_MAX) fail(b, "too many labels");
        for (uint32_t j = first_label; j != NONE; j = b->tokens[j].jump)
            if (equal_text(t, &b->tokens[j])) fail(b, "duplicate label");
        t->jump = first_label;
        first_label = i;
    }
    IfGroup branches[NEST_MAX];
    uint32_t loops[NEST_MAX];
    size_t nbranches = 0, nloops = 0;
    int header = T_NONE;
    for (uint32_t i = 0; i + 1 < b->count; ++i) {
        Token *t = &b->tokens[i];
        b->line = t->line;
        bool line_start = i == 0 || b->tokens[i - 1].kind == T_EOL ||
                          b->tokens[i - 1].kind == TK_LABEL;
        if (header != T_NONE && (t->kind == T_IF || t->kind == T_ELSEIF ||
            t->kind == T_ELSE || t->kind == T_ENDIF || t->kind == T_EOL)) {
            fail(b, "IF or ELSEIF requires THEN");
        }
        switch (t->kind) {
            case T_IF:
                header = T_IF;
                break;
            case T_GOSUB: case T_GOTO: {
                Token *name = &b->tokens[i + 1];
                if (name->kind != TK_NUMBER) fail(b, "expected a numeric label");
                for (uint32_t j = first_label; j != NONE; j = b->tokens[j].jump)
                    if (equal_text(name, &b->tokens[j])) { t->jump = j + 1; break; }
                if (t->jump == NONE) fail(b, "unknown label");
                break;
            }
            case T_THEN: {
                bool block = b->tokens[i + 1].kind == T_EOL;
                if (header == T_NONE) fail(b, "THEN without IF");
                if (header == T_ELSEIF) {
                    branches[nbranches - 1].condition = i;
                } else {
                    if (block) {
                        /* A completed inline ELSE ends at its physical EOL,
                         * even if its final statement opens a new block. */
                        while (nbranches && !branches[nbranches - 1].block) {
                            if (branches[nbranches - 1].condition != NONE) {
                                fail(b, "block IF cannot start inside an unmatched inline IF");
                            }
                            close_if(b, &branches[--nbranches], i + 1);
                        }
                    }
                    if (nbranches == NEST_MAX) fail(b, "IF nesting limit exceeded");
                    branches[nbranches++] = (IfGroup){i, NONE, block};
                }
                header = T_NONE;
                break;
            }
            case T_ELSE: case T_ELSEIF: {
                /* A second ELSE belongs to an enclosing inline IF. Finishing
                 * the inner arm here leaves control at the outer ELSE. */
                while (nbranches && !branches[nbranches - 1].block &&
                       branches[nbranches - 1].condition == NONE) {
                    close_if(b, &branches[--nbranches], i);
                }
                if (!nbranches) fail(b, "unmatched ELSE or ELSEIF");
                IfGroup *g = &branches[nbranches - 1];
                if (g->condition == NONE) fail(b, "duplicate ELSE");
                if (g->block && !line_start) fail(b, "block ELSE or ELSEIF must start a line");
                if (t->kind == T_ELSEIF) {
                    if (!g->block) fail(b, "ELSEIF outside block");
                    b->tokens[g->condition].kind = TK_THEN_TO_ELSEIF;
                    header = T_ELSEIF;
                }
                b->tokens[g->condition].jump = t->kind == T_ELSEIF ? i : i + 1;
                g->condition = NONE;
                t->jump = g->exits;
                g->exits = i;
                break;
            }
            case T_ENDIF:
                if (!line_start) fail(b, "ENDIF must start a line");
                if (!nbranches || !branches[nbranches - 1].block) fail(b, "unmatched ENDIF");
                close_if(b, &branches[--nbranches], i + 1);
                break;
            case T_EOL:
                while (nbranches && !branches[nbranches - 1].block)
                    close_if(b, &branches[--nbranches], i + 1);
                break;
            case T_FOR:
                if (nloops == NEST_MAX) fail(b, "FOR nesting limit exceeded");
                loops[nloops++] = i;
                break;
            case T_NEXT:
                if (!nloops) fail(b, "unmatched NEXT");
                t->jump = loops[--nloops];
                b->tokens[t->jump].jump = i + 1;
                break;
            default: break;
        }
    }
    if (nbranches) fail(b, "missing ENDIF");
    if (nloops) fail(b, "missing NEXT");
}

static Number integer(int64_t i) { return (Number){false, {.i = i}}; }
static Number real(double f) { return (Number){true, {.f = f}}; }
static double floating(Number n) { return n.real ? n.u.f : (double)n.u.i; }
static bool nonzero(Number n) { return n.real ? n.u.f != 0 : n.u.i != 0; }
static bool truth(const Value *v) { return v->string ? v->u.text[0] != 0 : nonzero(v->u.num); }
static Number checked_real(Basic *b, double value) {
    if (!isfinite(value)) fail(b, "numeric result out of range");
    return real(value);
}
static int compare_num(Number a, Number c) {
    if (!a.real && !c.real) return (a.u.i > c.u.i) - (a.u.i < c.u.i);
    /* Preserve integer precision even when the float is above 2^53. */
    if (!a.real) {
        double f = c.u.f;
        if (f >= 0x1p63) return -1;
        if (f < -0x1p63) return 1;
        int64_t i = (int64_t)f;
        if (a.u.i != i) return (a.u.i > i) ? 1 : -1;
        return ((double)i > f) - ((double)i < f);
    }
    if (!c.real) return -compare_num(c, a);
    return (a.u.f > c.u.f) - (a.u.f < c.u.f);
}
static Number numeric(Basic *b, const Value *v) {
    if (v->string) fail(b, "number expected");
    return v->u.num;
}
static void put_num(Value *v, Number n) { v->string = false; v->u.num = n; }
static void empty_text(Value *v) { v->string = true; v->u.text[0] = 0; }
static void append(Basic *b, char *dst, const char *src) {
    size_t a = strlen(dst), n = strlen(src);
    if (a + n > TEXT_MAX) fail(b, "string too long");
    memcpy(dst + a, src, n + 1);
}
static const char *formatted(const Value *v, char *number, size_t cap) {
    if (v->string) return v->u.text;
    if (v->u.num.real) snprintf(number, cap, "%g", v->u.num.u.f);
    else snprintf(number, cap, "%" PRId64, v->u.num.u.i);
    return number;
}
static Number read_num(Basic *b, const Token *t) {
    char buf[TOKEN_MAX + 1], *end;
    memcpy(buf, t->start, t->len);
    buf[t->len] = 0;
    bool hex = t->len > 1 && buf[0] == '0' && to_lower(0, buf[1]) == 'x';
    errno = 0;
    int64_t i = strtoll(buf, &end, hex ? 16 : 10);
    if (hex && (t->len < 3 || t->len > 10 || *end)) fail(b, "invalid hexadecimal number");
    if (!*end && errno != ERANGE) return integer(i);
    /* Reject spellings outside the BASIC decimal/exponent grammar, regardless
     * of additional formats accepted by a particular C library's strtod. */
    const char *p = buf;
    while (is_digit(*p)) ++p;
    if (*p == '.') { ++p; while (is_digit(*p)) ++p; }
    if (to_lower(0, *p) == 'e') {
        ++p;
        if (*p == '+' || *p == '-') ++p;
        if (!is_digit(*p)) fail(b, "invalid number");
        while (is_digit(*p)) ++p;
    }
    if (*p) fail(b, "invalid number");
    double f = strtod(buf, &end);
    if (*end) fail(b, "invalid number");
    return checked_real(b, f);
}
static size_t variable(Basic *b, const Token *t) {
    if (t->kind != TK_NAME) fail(b, "variable name expected");
    if (t->start[0] == '@') fail(b, "hardware gates are unavailable in the terminal profile");
    if (t->start[0] == '$') {
        static const char *const clock_names[] = {
            "$DATE", "$TIME", "$YEAR", "$MONTH", "$DAY", "$HOUR", "$MINUTE", "$SECOND"
        };
        for (size_t i = 0; i < COUNT(clock_names); ++i) {
            if (t->len == strlen(clock_names[i]) && same_name(t->start, clock_names[i], t->len)) {
                fail(b, "system clock strings are unavailable in the terminal profile");
            }
        }
    }
    for (size_t i = 0; i < b->nvars; ++i) {
        const char *name = b->vars[i].name;
        if (strlen(name) == t->len && same_name(name, t->start, t->len)) return i;
    }
    if (b->nvars == b->varcap) {
        if (b->nvars == VARS_MAX) fail(b, "too many variables");
        size_t cap = b->varcap ? b->varcap * 2 : 8;
        Var *vars = realloc(b->vars, cap * sizeof(*vars));
        if (!vars) fail(b, "out of memory");
        b->vars = vars;
        b->varcap = cap;
    }
    size_t i = b->nvars++;
    memcpy(b->vars[i].name, t->start, t->len);
    b->vars[i].name[t->len] = 0;
    if (t->start[0] == '$') empty_text(&b->vars[i].value);
    else put_num(&b->vars[i].value, integer(0));
    return i;
}
static void expect(Basic *b, int kind, const char *msg) {
    if (b->tokens[b->pc].kind != kind) fail(b, msg);
    ++b->pc;
}
static void read_string(const Token *t, Value *out) {
    const char *end = t->start + t->len - 1;
    char *dest = out->u.text;
    for (const char *p = t->start + 1; p < end; ++p) {
        char c = *p;
        if (c == '\\') {
            c = *++p;
            switch (to_lower(0, c)) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case 'a': c = '\a'; break;
                default: break;
            }
        }
        *dest++ = c;
    }
    *dest = 0;
    out->string = true;
}
static int precedence(int op) {
    switch (op) {
        case T_OR: return P_OR;
        case T_AND: return P_AND;
        case PUN('='): case TK_NE: case PUN('<'): case PUN('>'): case TK_LE: case TK_GE: return P_REL;
        case T_XOR: return P_XOR;
        case PUN('|'): return P_BOR;
        case PUN('&'): return P_BAND;
        case TK_SHL: return P_SHL;
        case TK_SHR: return P_SHR;
        case T_MIN: return P_MIN;
        case T_MAX: return P_MAX;
        case PUN('+'): case PUN('-'): return P_ADD;
        case PUN('*'): case PUN('/'): case PUN('%'): return P_MUL;
        case PUN('^'): return P_POW;
        default: return 0;
    }
}
static uint32_t bits32(Number n) {
    if (!n.real) return (uint32_t)n.u.i;
    double r = fmod(trunc(n.u.f), 4294967296.0);
    return (uint32_t)(r < 0 ? r + 4294967296.0 : r);
}
static int64_t signed32(uint32_t x) {
    return (x & UINT32_C(0x80000000)) ? (int64_t)x - INT64_C(4294967296) : (int64_t)x;
}
static Number arithmetic(Basic *b, int op, Number a, Number c) {
    bool ints = !a.real && !c.real;
    int64_t n;
    double x = floating(a), y = floating(c);
    switch (op) {
        case PUN('+'):
            if (ints && !__builtin_add_overflow(a.u.i, c.u.i, &n)) return integer(n);
            return checked_real(b, x + y);
        case PUN('-'):
            if (ints && !__builtin_sub_overflow(a.u.i, c.u.i, &n)) return integer(n);
            return checked_real(b, x - y);
        case PUN('*'):
            if (ints && !__builtin_mul_overflow(a.u.i, c.u.i, &n)) return integer(n);
            return checked_real(b, x * y);
        case PUN('/'):
            if (!nonzero(c)) fail(b, "division by zero");
            return checked_real(b, x / y);
        case PUN('%'):
            if (trunc(y) == 0) fail(b, "division by zero");
            if (ints) return integer(c.u.i == -1 ? 0 : a.u.i % c.u.i);
            if ((a.real && (x >= 0x1p63 || x < -0x1p63)) || (c.real && (y >= 0x1p63 || y < -0x1p63)))
                fail(b, "integer out of range");
            n = c.real ? (int64_t)y : c.u.i;
            return integer(n == -1 ? 0 : (a.real ? (int64_t)x : a.u.i) % n);
        case PUN('^'):
            if (ints && c.u.i >= 0 && c.u.i <= 63) {
                n = 1;
                int64_t i = 0;
                while (i < c.u.i && !__builtin_mul_overflow(n, a.u.i, &n)) ++i;
                if (i == c.u.i) return integer(n);
            }
            if (!nonzero(a) && y < 0) fail(b, "division by zero");
            return checked_real(b, pow(x, y));
        case T_MIN: return compare_num(a, c) < 0 ? a : c;
        case T_MAX: return compare_num(a, c) > 0 ? a : c;
        case PUN('|'): return integer(signed32(bits32(a) | bits32(c)));
        case PUN('&'): return integer(signed32(bits32(a) & bits32(c)));
        case T_XOR: return integer(signed32(bits32(a) ^ bits32(c)));
        case TK_SHL: case TK_SHR: {
            y = trunc(y);
            uint32_t u = bits32(a);
            if (y < 0) return integer(op == TK_SHR ? signed32(u) : 0);
            if (y >= 32) return integer(op == TK_SHR && signed32(u) < 0 ? -1 : 0);
            unsigned shift = (unsigned)y;
            if (op == TK_SHL) return integer(signed32(u << shift));
            return integer(signed32(signed32(u) < 0 ? ~(~u >> shift) : u >> shift));
        }
        default: fail(b, "invalid operator");
    }
    return integer(0);
}
static void combine(Basic *b, Value *left, int op, const Value *right) {
    if (precedence(op) == P_REL) {
        int order = 0;
        bool mismatch = left->string != right->string;
        if (mismatch && op != PUN('=') && op != TK_NE) fail(b, "incompatible comparison");
        if (!mismatch) order = left->string ? strcmp(left->u.text, right->u.text) : compare_num(left->u.num, right->u.num);
        bool result;
        switch (op) {
            case PUN('='): result = !mismatch && order == 0; break;
            case TK_NE: result = mismatch || order != 0; break;
            case PUN('<'): result = order < 0; break;
            case PUN('>'): result = order > 0; break;
            case TK_LE: result = order <= 0; break;
            default: result = order >= 0; break;
        }
        put_num(left, integer(result));
    } else if (op == T_AND || op == T_OR) {
        bool a = truth(left), c = truth(right);
        put_num(left, integer(op == T_AND ? a && c : a || c));
    } else if (op == PUN('+') && left->string && right->string) {
        append(b, left->u.text, right->u.text);
    } else {
        Number x = numeric(b, left), y = numeric(b, right);
        put_num(left, arithmetic(b, op, x, y));
    }
}
static Number function(Basic *b, int op, Number a) {
    double x = floating(a), r;
    switch (op) {
        case T_ABS: return compare_num(a, integer(0)) < 0 ? arithmetic(b, PUN('-'), integer(0), a) : a;
        case T_FLOOR:
            if (!a.real) return a;
            r = floor(x);
            return r >= -0x1p63 && r < 0x1p63 ? integer((int64_t)r) : real(r);
        case T_SIN: r = sin(x); break;
        case T_COS: r = cos(x); break;
        case T_SQRT: r = sqrt(x); break;
        case T_LOG: r = log10(x); break;
        default: r = log(x); break;
    }
    return checked_real(b, r);
}
/* Values live in a bounded heap-backed scratch area. Every recursion level is
 * checked before descending; BASIC strings never take up a C stack frame. */
static Value *expression(Basic *b, int min_prec) {
    if (b->depth >= EXPR_MAX) fail(b, "expression nesting limit exceeded");
    Value *v = &b->scratch[b->depth++];
    const Token *t = &b->tokens[b->pc++];
    switch (t->kind) {
        case TK_NUMBER: put_num(v, read_num(b, t)); break;
        case TK_STRING: read_string(t, v); break;
        case TK_NAME: { size_t i = variable(b, t); *v = b->vars[i].value; break; }
        case PUN('('):
            *v = *expression(b, 1);
            expect(b, PUN(')'), "missing closing parenthesis");
            break;
        case T_NOT:
            put_num(v, integer(!truth(expression(b, P_NOT))));
            break;
        case PUN('+'): case PUN('-'): case PUN('~'): {
            Number n = numeric(b, expression(b, P_POW + 1));
            if (t->kind == PUN('-')) n = arithmetic(b, PUN('-'), integer(0), n);
            else if (t->kind == PUN('~')) n = integer(signed32(~bits32(n)));
            put_num(v, n);
            break;
        }
        case T_ABS: case T_FLOOR: case T_SIN: case T_COS: case T_SQRT: case T_LOG: case T_LN:
            /* Parenthesized and prefix forms both bind before power. */
            put_num(v, function(b, t->kind, numeric(b, expression(b, P_POW + 1))));
            break;
        default: fail(b, "expression expected");
    }
    while (true) {
        int op = b->tokens[b->pc].kind, p = precedence(op);
        if (p < min_prec) break;
        ++b->pc;
        Value *rhs = expression(b, p + (op == PUN('^') ? 0 : 1));
        combine(b, v, op, rhs);
    }
    --b->depth;
    return v;
}

static bool list_separator(Basic *b) {
    int k = b->tokens[b->pc].kind;
    if (k != PUN(',') && k != PUN(';')) return false;
    ++b->pc;
    return true;
}
static bool starts_expr(int k) {
    return k == TK_NUMBER || k == TK_STRING || k == TK_NAME || k == T_NOT ||
           k == PUN('(') || k == PUN('-') || k == PUN('+') || k == PUN('~') ||
           (k >= T_ABS && k <= T_LN);
}

/* Build the entire list before displaying or assigning it. The original
 * permits empty items and an optional trailing separator. */
static void value_list(Basic *b, char *dest) {
    dest[0] = 0;
    do {
        if (starts_expr(b->tokens[b->pc].kind)) {
            char number[48];
            const char *s = formatted(expression(b, 1), number, sizeof(number));
            append(b, dest, s);
        }
    } while (list_separator(b));
}

static void print_list(Basic *b) {
    char buf[TEXT_MAX + 1];
    value_list(b, buf);
    if (fputs(buf, b->out) < 0) fail(b, "output error");
}
static int stream_line(FILE *in, char *buf, size_t cap) {
    size_t n = 0;
    bool too_long = false;
    int c;
    while ((c = fgetc(in)) != EOF && c != '\n' && c != '\r') {
        if (n + 1 < cap && c != 0) buf[n++] = (char)c;
        else too_long = true;
    }
    if (c == '\r') {
        int next = fgetc(in);
        if (next != '\n' && next != EOF) ungetc(next, in);
    }
    buf[n] = 0;
    if (too_long || ferror(in)) return -1;
    return c != EOF || n != 0;
}
static void input(Basic *b) {
    if (b->tokens[b->pc].kind == TK_STRING) {
        Value *v = expression(b, 1);
        if (!v->string) fail(b, "string prompt expected");
        expect(b, PUN(','), "INPUT prompt requires comma");
        if (fputs(v->u.text, b->out) < 0) fail(b, "output error");
    }
    size_t i = variable(b, &b->tokens[b->pc++]);
    if (fflush(b->out) != 0) fail(b, "output error");
    char buf[TEXT_MAX + 1];
    int r = b->reader ? b->reader(b->reader_context, buf, sizeof(buf)) : stream_line(b->in, buf, sizeof(buf));
    if (r <= 0) fail(b, r < 0 ? "input error or line too long" : "end of input");
    Value *v = &b->vars[i].value;
    if (v->string) {
        strcpy(v->u.text, buf);
    } else {
        char *end_int, *end_float;
        errno = 0;
        int64_t n = strtoll(buf, &end_int, 10);
        bool exact = errno != ERANGE;
        double f = strtod(buf, &end_float);
        if (end_float == buf) put_num(v, integer(0));
        else if (exact && end_int == end_float) put_num(v, integer(n));
        else put_num(v, checked_real(b, f));
    }
}
static void assignment(Basic *b, const Token *t) {
    size_t i = variable(b, t);
    expect(b, PUN('='), "unknown command or missing equals sign");
    if (b->vars[i].value.string) {
        char buf[TEXT_MAX + 1] = "";
        value_list(b, buf);
        strcpy(b->vars[i].value.u.text, buf);
    } else {
        Number n = numeric(b, expression(b, 1));
        put_num(&b->vars[i].value, n);
    }
}
static bool in_loop(Number value, Number limit, Number step) {
    int cmp = compare_num(value, limit);
    return compare_num(step, integer(0)) > 0 ? cmp <= 0 : cmp >= 0;
}
static void start_loop(Basic *b, const Token *t) {
    size_t i = variable(b, &b->tokens[b->pc++]);
    if (b->vars[i].value.string) fail(b, "loop variable must be numeric");
    expect(b, PUN('='), "FOR requires equals sign");
    Number from = numeric(b, expression(b, 1));
    put_num(&b->vars[i].value, from);
    expect(b, T_TO, "FOR requires TO");
    Number limit = numeric(b, expression(b, 1)), step = integer(1);
    if (b->tokens[b->pc].kind == T_STEP) {
        ++b->pc;
        step = numeric(b, expression(b, 1));
    }
    if (!nonzero(step)) fail(b, "zero FOR step");
    if (!in_loop(from, limit, step)) { b->pc = t->jump; return; }
    /* GOTO can re-enter an active loop. Replace that frame and any inner
     * loops, so re-entering the same FOR does not exhaust the loop stack. */
    for (size_t j = 0; j < b->nloops; ++j) {
        if (b->loops[j].body == b->pc) {
            b->nloops = j;
            break;
        }
    }
    if (b->nloops == NEST_MAX) fail(b, "FOR nesting limit exceeded");
    b->loops[b->nloops++] = (Loop){b->pc, t->jump, i, limit, step};
}
static void next_loop(Basic *b) {
    if (!b->nloops || b->loops[b->nloops - 1].end != b->pc) fail(b, "NEXT without active FOR");
    Loop *loop = &b->loops[b->nloops - 1];
    Value *v = &b->vars[loop->var].value;
    Number n = arithmetic(b, PUN('+'), v->u.num, loop->step);
    put_num(v, n);
    if (in_loop(n, loop->limit, loop->step)) b->pc = loop->body;
    else --b->nloops;
}
static void change_bit(Basic *b, int op) {
    size_t i = variable(b, &b->tokens[b->pc++]);
    expect(b, PUN(','), "bit statement expects a comma");
    Number position = numeric(b, expression(b, 1));
    uint32_t u = bits32(numeric(b, &b->vars[i].value));
    double n = trunc(floating(position));
    if (n >= 0 && n < 32) {
        uint32_t mask = UINT32_C(1) << (unsigned)n;
        if (op == T_SETBIT) u |= mask;
        else if (op == T_RESETBIT) u &= ~mask;
        else u ^= mask;
    }
    put_num(&b->vars[i].value, integer(signed32(u)));
}

/* Keep the evaluator outside the setjmp frame (GCC otherwise inlines both). */
static __attribute__((noinline)) void execute(Basic *b) {
    uint32_t evaluate_elseif = NONE;
    uint32_t steps = 0;
    b->pc = 0;
    for (;;) {
        const Token *t = &b->tokens[b->pc++];
        b->line = t->line;
        switch (t->kind) {
            case T_FINISHED: case T_END: case T_EXIT: return;
            case T_EOL: case T_ENDIF: case TK_LABEL: continue;
            default: break;
        }
        if (++steps > BASIC_STEP_LIMIT) fail(b, "statement limit exceeded");
        switch (t->kind) {
            case T_PRINT: print_list(b); break;
            case T_SETBIT: case T_RESETBIT: case T_TOGGLEBIT: change_bit(b, t->kind); break;
            case T_INPUT: input(b); break;
            case TK_NAME: assignment(b, t); break;
            case T_IF: case T_ELSEIF: {
                if (t->kind == T_ELSEIF && evaluate_elseif != b->pc - 1) { b->pc = t->jump; break; }
                evaluate_elseif = NONE;
                /* mpBASIC tests string conditions by emptiness; "0" is true. */
                bool condition = truth(expression(b, 1));
                const Token *branch = &b->tokens[b->pc];
                if (branch->kind != T_THEN && branch->kind != TK_THEN_TO_ELSEIF) {
                    fail(b, "IF requires THEN");
                }
                ++b->pc;
                if (!condition) {
                    b->pc = branch->jump;
                    /* Falling through an inner inline IF can land at the very
                     * same ELSEIF, but only its own preceding THEN may enter it. */
                    if (branch->kind == TK_THEN_TO_ELSEIF) evaluate_elseif = b->pc;
                }
                break;
            }
            case T_ELSE: b->pc = t->jump; break;
            case T_FOR: start_loop(b, t); break;
            case T_NEXT: next_loop(b); break;
            case T_EXITFOR:
                if (!b->nloops) fail(b, "EXITFOR without active FOR");
                b->pc = b->loops[--b->nloops].end;
                break;
            case T_GOSUB:
                if (b->ncalls == NEST_MAX) fail(b, "subroutine nesting limit exceeded");
                b->calls[b->ncalls++] = b->pc + 1;
                b->pc = t->jump;
                break;
            case T_GOTO: b->pc = t->jump; break;
            case T_RETURN:
                if (!b->ncalls) fail(b, "RETURN without GOSUB");
                b->pc = b->calls[--b->ncalls];
                break;
            default: fail(b, "unsupported statement or syntax error");
        }
    }
}

Basic *basic_new(FILE *in, FILE *out, FILE *err) {
    if (!in || !out || !err) return NULL;
    Basic *b = calloc(1, sizeof(*b));
    if (b) { b->in = in; b->out = out; b->err = err; }
    return b;
}
void basic_set_reader(Basic *b, int (*reader)(void *, char *, size_t), void *context) {
    b->reader = reader;
    b->reader_context = context;
}
void basic_reset(Basic *b) {
    if (b) { free(b->vars); b->vars = NULL; b->nvars = b->varcap = 0; }
}
void basic_free(Basic *b) {
    if (b) { basic_reset(b); free(b->tokens); free(b); }
}
int basic_run(Basic *b, const char *source) {
    if (!b || !source) return 1;
    b->line = 1;
    b->count = b->depth = b->nloops = b->ncalls = 0;
    int rc;
    if (setjmp(b->handler)) {
        rc = 1;
    } else {
        rc = 0;
        tokenize(b, source);
        link_program(b);
        execute(b);
        if (fflush(b->out) != 0) fail(b, "output error");
    }
    free(b->tokens);
    b->tokens = NULL;
    b->cap = b->count = 0;
    return rc ? 1 : 0;
}

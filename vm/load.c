/*
 * Reading a bytecode file (docs/bytecode.md)
 *
 * Nothing is trusted: every instruction, argument, label and name is checked, and each block's
 * stack is walked to prove it balances, so a file that loads is one the VM can run. The walk
 * also gives each block's greatest stack depth, which sizes its frame.
 *
 * The loader gives up at the first problem, so unlike the rest of the VM it leaves with
 * longjmp (a jump straight back to load(), skipping every function in between): nothing it
 * has built is needed once the file is refused, and the program ends then anyway.
 */
#include "gazvm.h"

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- The instruction table ------------------------------------------------------------ */

/* Argument kinds */
enum { K_LABEL, K_VALUE, K_SLOT, K_GLOBAL, K_STATIC, K_CAPTURE, K_COUNT, K_LAMBDA, K_FUNCTION,
       K_CALLABLE, K_BUILTIN, K_KIND, K_MEMBER, K_PATH, K_ELEMENT_PATH, K_TYPE };

/* A pops count that depends on the arguments */
enum { POPS_PATH = -1, POPS_KEYS = -2, POPS_COUNT = -3, POPS_COUNT1 = -4, POPS_COUNT2 = -5, POPS_COUNT3 = -6 };

typedef struct {
    const char *name;
    int nargs;
    int kinds[3];
    int pops, pushes;
} InstrInfo;

static const InstrInfo INFO[OP_COUNT] = {
    [OP_LABEL] = {"LABEL", 1, {K_LABEL}, 0, 0},
    [OP_PUSH] = {"PUSH", 1, {K_VALUE}, 0, 1},
    [OP_POP] = {"POP", 0, {0}, 1, 0},
    [OP_PRINT] = {"PRINT", 0, {0}, 1, 0},
    [OP_LOAD] = {"LOAD", 1, {K_SLOT}, 0, 1},
    [OP_LOAD_QUIET] = {"LOAD_QUIET", 1, {K_SLOT}, 0, 1},
    [OP_STORE] = {"STORE", 1, {K_SLOT}, 1, 0},
    [OP_LOAD_GLOBAL] = {"LOAD_GLOBAL", 1, {K_GLOBAL}, 0, 1},
    [OP_LOAD_QUIET_GLOBAL] = {"LOAD_QUIET_GLOBAL", 1, {K_GLOBAL}, 0, 1},
    [OP_STORE_GLOBAL] = {"STORE_GLOBAL", 1, {K_GLOBAL}, 1, 0},
    [OP_LOAD_CAPTURED] = {"LOAD_CAPTURED", 1, {K_CAPTURE}, 0, 1},
    [OP_LOAD_QUIET_CAPTURED] = {"LOAD_QUIET_CAPTURED", 1, {K_CAPTURE}, 0, 1},
    [OP_STORE_CAPTURED] = {"STORE_CAPTURED", 1, {K_CAPTURE}, 1, 0},
    [OP_LOAD_STATIC] = {"LOAD_STATIC", 1, {K_STATIC}, 0, 1},
    [OP_STORE_STATIC] = {"STORE_STATIC", 1, {K_STATIC}, 1, 0},
    [OP_ADD] = {"ADD", 0, {0}, 2, 1},
    [OP_SUB] = {"SUB", 0, {0}, 2, 1},
    [OP_MUL] = {"MUL", 0, {0}, 2, 1},
    [OP_DIV] = {"DIV", 0, {0}, 2, 1},
    [OP_MOD] = {"MOD", 0, {0}, 2, 1},
    [OP_POW] = {"POW", 0, {0}, 2, 1},
    [OP_BIT_AND] = {"BIT_AND", 0, {0}, 2, 1},
    [OP_BIT_OR] = {"BIT_OR", 0, {0}, 2, 1},
    [OP_BIT_XOR] = {"BIT_XOR", 0, {0}, 2, 1},
    [OP_SHL] = {"SHL", 0, {0}, 2, 1},
    [OP_SHR] = {"SHR", 0, {0}, 2, 1},
    [OP_BIT_NOT] = {"BIT_NOT", 0, {0}, 1, 1},
    [OP_CONCAT] = {"CONCAT", 0, {0}, 2, 1},
    [OP_EQUALS] = {"EQUALS", 0, {0}, 2, 1},
    [OP_NOT_EQUALS] = {"NOT_EQUALS", 0, {0}, 2, 1},
    [OP_LT] = {"LT", 0, {0}, 2, 1},
    [OP_LE] = {"LE", 0, {0}, 2, 1},
    [OP_GT] = {"GT", 0, {0}, 2, 1},
    [OP_GE] = {"GE", 0, {0}, 2, 1},
    [OP_CMP] = {"CMP", 0, {0}, 2, 1},
    [OP_NOT] = {"NOT", 0, {0}, 1, 1},
    [OP_NO_MATCH] = {"NO_MATCH", 0, {0}, 1, 0},
    [OP_NO_CONDITION] = {"NO_CONDITION", 0, {0}, 0, 0},
    [OP_CONCAT_ASSIGN] = {"CONCAT_ASSIGN", 1, {K_SLOT}, 1, 1},
    [OP_CONCAT_ASSIGN_GLOBAL] = {"CONCAT_ASSIGN_GLOBAL", 1, {K_GLOBAL}, 1, 1},
    [OP_CONCAT_ASSIGN_CAPTURED] = {"CONCAT_ASSIGN_CAPTURED", 1, {K_CAPTURE}, 1, 1},
    [OP_NEG] = {"NEG", 0, {0}, 1, 1},
    [OP_INC] = {"INC", 0, {0}, 1, 1},
    [OP_DEC] = {"DEC", 0, {0}, 1, 1},
    [OP_JMP] = {"JMP", 1, {K_LABEL}, 0, 0},
    [OP_JZ] = {"JZ", 1, {K_LABEL}, 1, 0},
    [OP_JNN] = {"JNN", 1, {K_LABEL}, 1, 0},
    [OP_NEW_ARRAY] = {"NEW_ARRAY", 0, {0}, 0, 1},
    [OP_ARRAY_PUSH] = {"ARRAY_PUSH", 0, {0}, 2, 1},
    [OP_ARRAY_EXTEND] = {"ARRAY_EXTEND", 0, {0}, 2, 1},
    [OP_NEW_MAP] = {"NEW_MAP", 0, {0}, 0, 1},
    [OP_MAP_EXTEND] = {"MAP_EXTEND", 0, {0}, 2, 1},
    [OP_MAP_SET] = {"MAP_SET", 0, {0}, 3, 1},
    [OP_KEY_CHECK] = {"KEY_CHECK", 0, {0}, 1, 1},
    [OP_FOREACH_CHECK] = {"FOREACH_CHECK", 0, {0}, 1, 1},
    [OP_FOREACH_NEXT] = {"FOREACH_NEXT", 3, {K_SLOT, K_SLOT, K_LABEL}, 0, 1},
    [OP_FOREACH_NEXT_KEY] = {"FOREACH_NEXT_KEY", 3, {K_SLOT, K_SLOT, K_LABEL}, 0, 2},
    [OP_DESTRUCTURE] = {"DESTRUCTURE", 1, {K_COUNT}, 1, 1},
    [OP_DESTRUCTURE_REST] = {"DESTRUCTURE_REST", 1, {K_COUNT}, 1, 1},
    [OP_INDEX_GET] = {"INDEX_GET", 0, {0}, 2, 1},
    [OP_INDEX_GET_QUIET] = {"INDEX_GET_QUIET", 0, {0}, 2, 1},
    [OP_INDEX_GET_EXISTING] = {"INDEX_GET_EXISTING", 0, {0}, 2, 1},
    [OP_SET_PATH] = {"SET_PATH", 2, {K_PATH, K_SLOT}, POPS_PATH, 1},
    [OP_SET_PATH_GLOBAL] = {"SET_PATH_GLOBAL", 2, {K_PATH, K_GLOBAL}, POPS_PATH, 1},
    [OP_SET_PATH_STATIC] = {"SET_PATH_STATIC", 2, {K_PATH, K_STATIC}, POPS_PATH, 1},
    [OP_SET_PATH_CAPTURED] = {"SET_PATH_CAPTURED", 2, {K_PATH, K_CAPTURE}, POPS_PATH, 1},
    [OP_SET_PATH_THIS] = {"SET_PATH_THIS", 1, {K_PATH}, POPS_PATH, 1},
    [OP_DELETE_PATH] = {"DELETE_PATH", 2, {K_ELEMENT_PATH, K_SLOT}, POPS_KEYS, 0},
    [OP_DELETE_PATH_GLOBAL] = {"DELETE_PATH_GLOBAL", 2, {K_ELEMENT_PATH, K_GLOBAL}, POPS_KEYS, 0},
    [OP_DELETE_PATH_STATIC] = {"DELETE_PATH_STATIC", 2, {K_ELEMENT_PATH, K_STATIC}, POPS_KEYS, 0},
    [OP_DELETE_PATH_CAPTURED] = {"DELETE_PATH_CAPTURED", 2, {K_ELEMENT_PATH, K_CAPTURE}, POPS_KEYS, 0},
    [OP_DELETE_PATH_THIS] = {"DELETE_PATH_THIS", 1, {K_ELEMENT_PATH}, POPS_KEYS, 0},
    [OP_CALL] = {"CALL", 2, {K_FUNCTION, K_COUNT}, POPS_COUNT, 1},
    [OP_CALL_BUILTIN] = {"CALL_BUILTIN", 2, {K_BUILTIN, K_COUNT}, POPS_COUNT, 1},
    [OP_CALL_VALUE] = {"CALL_VALUE", 1, {K_COUNT}, POPS_COUNT1, 1},
    [OP_ARGC] = {"ARGC", 0, {0}, 0, 1},
    [OP_CHECK_PARAM] = {"CHECK_PARAM", 2, {K_SLOT, K_TYPE}, 0, 0},
    [OP_CHECK_RETURN] = {"CHECK_RETURN", 1, {K_TYPE}, 1, 1},
    [OP_RET] = {"RET", 0, {0}, 1, 0},
    [OP_PUSH_FN] = {"PUSH_FN", 1, {K_CALLABLE}, 0, 1},
    [OP_MAKE_CLOSURE] = {"MAKE_CLOSURE", 1, {K_LAMBDA}, 0, 1},
    [OP_PUSH_KIND] = {"PUSH_KIND", 1, {K_KIND}, 0, 1},
    [OP_NEW] = {"NEW", 2, {K_KIND, K_COUNT}, POPS_COUNT, 1},
    [OP_CALL_CONSTRUCTOR] = {"CALL_CONSTRUCTOR", 1, {K_KIND}, 0, 1},
    [OP_CALL_PARENT] = {"CALL_PARENT", 3, {K_KIND, K_MEMBER, K_COUNT}, POPS_COUNT, 1},
    [OP_BIND_PARENT] = {"BIND_PARENT", 2, {K_KIND, K_MEMBER}, 0, 1},
    [OP_LOAD_THIS] = {"LOAD_THIS", 0, {0}, 0, 1},
    [OP_LOAD_FIELD] = {"LOAD_FIELD", 1, {K_MEMBER}, 0, 1},
    [OP_SET_FIELD] = {"SET_FIELD", 1, {K_MEMBER}, 1, 1},
    [OP_GET_PROPERTY] = {"GET_PROPERTY", 1, {K_MEMBER}, 1, 1},
    [OP_GET_PROPERTY_QUIET] = {"GET_PROPERTY_QUIET", 1, {K_MEMBER}, 1, 1},
    [OP_GET_PROPERTY_EXISTING] = {"GET_PROPERTY_EXISTING", 1, {K_MEMBER}, 1, 1},
    [OP_GET_METHOD] = {"GET_METHOD", 1, {K_MEMBER}, 1, 2},
    [OP_CALL_METHOD] = {"CALL_METHOD", 2, {K_COUNT, K_MEMBER}, POPS_COUNT2, 1},
    [OP_TRY] = {"TRY", 1, {K_LABEL}, 0, 0},
    [OP_END_TRY] = {"END_TRY", 0, {0}, 0, 0},
    [OP_CATCH_MATCH] = {"CATCH_MATCH", 2, {K_KIND, K_LABEL}, 1, 1},
    [OP_CATCH_VALUE] = {"CATCH_VALUE", 0, {0}, 1, 1},
    [OP_RETHROW] = {"RETHROW", 0, {0}, 1, 0},
    [OP_THROW] = {"THROW", 0, {0}, 1, 0},
    [OP_HALT] = {"HALT", 0, {0}, 0, 0},
    [OP_UNSET_ARG] = {"UNSET_ARG", 1, {K_COUNT}, 0, 1},
    [OP_PASSED] = {"PASSED", 2, {K_SLOT, K_LABEL}, 0, 0},
    [OP_CALL_METHOD_NAMED] = {"CALL_METHOD_NAMED", 2, {K_COUNT, K_MEMBER}, POPS_COUNT3, 1},
    [OP_CALL_VALUE_NAMED] = {"CALL_VALUE_NAMED", 1, {K_COUNT}, POPS_COUNT2, 1},
    [OP_WITH] = {"WITH", 1, {K_COUNT}, POPS_COUNT2, 1},
};

/* An instruction as read, before its names are resolved */
typedef struct RawInstr {
    int op;
    int ints[3];        /* slot, count and lambda arguments */
    Str *names[3];      /* label, function, kind, member... arguments, interned */
    const char *text;   /* the line as written, for a message; only while the file is read */
    Value value;        /* PUSH's value */
    Path *path;
    Str *file;
    int line;
} RawInstr;

/* ---- Reading lines --------------------------------------------------------------------- */

static jmp_buf failed;
static Str *file_path;      /* the bytecode file, as the user named it */
static Str *base_dir;       /* the directory source paths are resolved against */
static char **lines;
static int nlines, at_line; /* at_line: the line just read, counting from 1 */

static _Noreturn void fail_at(bool locate, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static _Noreturn void fail_at(bool locate, const char *fmt, ...) {
    Buf b = {0};
    char small[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(small, sizeof small, fmt, args);
    va_end(args);
    buf_adds(&b, small);
    vm_error = error_new(buf_to_str(&b), file_path, locate ? at_line : 0, locate);
    longjmp(failed, 1);
}
#define fail(...) fail_at(true, __VA_ARGS__)

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' || c == '\0'; }

/* The next line with anything on it, trimmed, or NULL at the end of the file */
static char *next_line(void) {
    while (at_line < nlines) {
        char *line = lines[at_line++];
        while (*line && is_space(*line)) line++;
        size_t len = strlen(line);
        while (len && is_space(line[len - 1])) line[--len] = '\0';
        if (len) return line;
    }
    return NULL;
}

/* A line's words, split on runs of whitespace */
typedef struct { char **w; int n; } Words;

/*
 * w[] points into one buffer that every call reuses, growing it when a line is longer than any
 * before, so the words last only until the next line is split: a malloc and a free per line
 * were most of the time it took to read the compiler. Nothing holds two lines' words at once.
 */
static void split_words(const char *line, Words *out) {
    static char *copy;
    static char **words;
    static size_t cap;
    size_t len = strlen(line);
    if (len + 1 > cap) {
        cap = (len + 1) * 2;
        copy = xrealloc(copy, cap);
        words = xrealloc(words, (cap / 2 + 2) * sizeof(char *));   /* never more words than that */
    }
    memcpy(copy, line, len + 1);
    out->w = words;
    out->n = 0;
    char *p = copy;
    while (*p) {
        while (*p && is_space(*p)) p++;
        if (!*p) break;
        out->w[out->n++] = p;
        while (*p && !is_space(*p)) p++;
        if (*p) *p++ = '\0';
    }
    if (out->n == 0) out->w[out->n++] = p;
}

static const char *word(Words *w, int i) {
    if (i >= w->n) fail("Unexpected end of line");
    return w->w[i];
}

/* A count: a whole number written in decimal */
static int count(const char *word) {
    if (!*word) fail("Expected a number but found '%s'", word);
    long long n = 0;
    for (const char *p = word; *p; p++) {
        if (*p < '0' || *p > '9') fail("Expected a number but found '%s'", word);
        /* Refused rather than clamped: a count that doesn't fit is a count nothing meant */
        if (n > INT_MAX) fail("Number too large: %s", word);
        n = n * 10 + (*p - '0');
    }
    if (n > INT_MAX) fail("Number too large: %s", word);
    return (int)n;
}

static Str *intern(const char *s) { return str_intern(s, strlen(s)); }

/* ---- Literals ------------------------------------------------------------------------- */

/*
 * A PUSH value or an @ line's file is a GazLang literal, read with the part of GazLang's lexer
 * that literals use. Every problem inside one is reported as "Bad value '<the literal>':
 * <reason>", the reason being the lexer's message, or the reader's own, which is itself
 * worded as a bad value ("Bad value: expected '=>'"), so those say "Bad value" twice.
 */

typedef enum { L_EOF, L_MINUS, L_LBRACKET, L_RBRACKET, L_LBRACE, L_RBRACE, L_COMMA, L_ARROW,
               L_INT, L_FLOAT, L_STRING, L_TRUE, L_FALSE, L_NULL, L_OTHER } LitKind;

typedef struct {
    const char *text;   /* the whole literal, for messages */
    const char *p;
    int depth;          /* lists and maps open, which items() reads by recursion */
} LitLexer;

typedef struct {
    LitKind kind;
    Value value;
    bool too_large;         /* the digits of the smallest int, which only fit after a minus */
    const char *type;       /* L_OTHER: the token type the lexer would give it */
} Lit;

#define SHOWN_LITERAL 100   /* bytes of a bad literal an error shows */
static _Noreturn void bad_value(LitLexer *lx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static _Noreturn void bad_value(LitLexer *lx, const char *fmt, ...) {
    char reason[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(reason, sizeof reason, fmt, args);
    va_end(args);
    /* At most the first SHOWN_LITERAL bytes of the literal, cut where a character starts, so a
       long one (a mutant nested deep, say) leaves room in fail()'s message for the reason */
    size_t shown = strlen(lx->text);
    const char *more = "";
    if (shown > SHOWN_LITERAL) {
        shown = SHOWN_LITERAL;
        while (shown > 0 && ((unsigned char)lx->text[shown] & 0xC0) == 0x80) shown--;
        more = "...";
    }
    fail("Bad value '%.*s%s': %s", (int)shown, lx->text, more, reason);
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static void add_utf8(Buf *b, uint32_t cp) {
    if (cp < 0x80) {
        buf_addc(b, (char)cp);
    } else if (cp < 0x800) {
        buf_addc(b, (char)(0xC0 | (cp >> 6)));
        buf_addc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        buf_addc(b, (char)(0xE0 | (cp >> 12)));
        buf_addc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_addc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        buf_addc(b, (char)(0xF0 | (cp >> 18)));
        buf_addc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        buf_addc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_addc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

/* Token types for what a literal can't hold, longest match first, as the lexer names them */
static const char *OPERATORS[][2] = {
    {"<=>", "SPACESHIP"}, {"<<=", "SHIFT_LEFT_ASSIGN"}, {">>=", "SHIFT_RIGHT_ASSIGN"}, {"..=", "CONCAT_ASSIGN"},
    {"...", "SPREAD"}, {"?\?=", "COALESCE_ASSIGN"},
    {"+=", "PLUS_ASSIGN"}, {"++", "INCREMENT"}, {"-=", "MINUS_ASSIGN"}, {"--", "DECREMENT"}, {"->", "ARROW"},
    {"*=", "MULTIPLY_ASSIGN"}, {"/=", "DIVIDE_ASSIGN"}, {"%=", "MODULO_ASSIGN"}, {"&=", "BIT_AND_ASSIGN"},
    {"&&", "AND"}, {"|=", "BIT_OR_ASSIGN"}, {"||", "OR"}, {"^=", "BIT_XOR_ASSIGN"}, {"<=", "LESS_EQUALS"},
    {"<<", "SHIFT_LEFT"}, {">=", "GREATER_EQUALS"}, {">>", "SHIFT_RIGHT"}, {"==", "EQUALS"}, {"!=", "NOT_EQUALS"},
    {"..", "CONCAT"}, {"??", "COALESCE"},
    {"+", "PLUS"}, {"*", "MULTIPLY"}, {"/", "DIVIDE"}, {"%", "MODULO"}, {"&", "BIT_AND"}, {"|", "BIT_OR"},
    {"^", "BIT_XOR"}, {"<", "LESS_THAN"}, {">", "GREATER_THAN"}, {"=", "ASSIGN"}, {"!", "NOT"}, {"?", "QUESTION"},
    {"(", "LEFT_PAREN"}, {")", "RIGHT_PAREN"}, {";", "SEMICOLON"}, {":", "COLON"}, {"~", "BIT_NOT"},
};
/* The lexer's keywords (Lexer::KEYWORDS in lib/syntax.gaz), but true, false and null, read above */
static const char *KEYWORDS[][2] = {
    {"echo", "ECHO"}, {"if", "IF"}, {"else", "ELSE"}, {"while", "WHILE"}, {"for", "FOR"}, {"foreach", "FOREACH"},
    {"as", "AS"}, {"break", "BREAK"}, {"continue", "CONTINUE"}, {"fn", "FN"}, {"return", "RETURN"},
    {"delete", "DELETE"}, {"match", "MATCH"}, {"default", "DEFAULT"}, {"const", "CONST"}, {"include", "INCLUDE"}, {"import", "IMPORT"},
    {"try", "TRY"}, {"catch", "CATCH"}, {"finally", "FINALLY"}, {"throw", "THROW"}, {"kind", "KIND"},
    {"extends", "EXTENDS"}, {"abstract", "ABSTRACT"}, {"interface", "INTERFACE"}, {"implements", "IMPLEMENTS"},
    {"final", "FINAL"}, {"namespace", "NAMESPACE"}, {"use", "USE"}, {"pub", "PUB"}, {"kin", "KIN"},
    {"static", "STATIC"}, {"shared", "SHARED"}, {"readonly", "READONLY"}, {"enum", "ENUM"}, {"with", "WITH"},
};

static bool is_word(char c) { return is_alpha(c) || is_digit(c) || c == '_'; }

/* One token of a literal */
static Lit lit_next(LitLexer *lx) {
    Lit t = {L_EOF, {0}, false, NULL};
    for (;;) {
        while (*lx->p == ' ' || *lx->p == '\t' || *lx->p == '\n' || *lx->p == '\r') lx->p++;
        if (lx->p[0] == '/' && lx->p[1] == '/') {
            while (*lx->p) lx->p++;
        } else if (lx->p[0] == '/' && lx->p[1] == '*') {
            const char *end = strstr(lx->p + 2, "*/");
            if (!end) bad_value(lx, "Unterminated block comment");
            lx->p = end + 2;
        } else {
            break;
        }
    }
    char c = *lx->p;
    if (!c) return t;
    if (c == '[') { lx->p++; t.kind = L_LBRACKET; return t; }
    if (c == ']') { lx->p++; t.kind = L_RBRACKET; return t; }
    if (c == '{') { lx->p++; t.kind = L_LBRACE; return t; }
    if (c == '}') { lx->p++; t.kind = L_RBRACE; return t; }
    if (c == ',') { lx->p++; t.kind = L_COMMA; return t; }
    if (c == '=' && lx->p[1] == '>') { lx->p += 2; t.kind = L_ARROW; return t; }
    if (c == '-' && lx->p[1] != '=' && lx->p[1] != '-' && lx->p[1] != '>') { lx->p++; t.kind = L_MINUS; return t; }

    if (is_digit(c)) {
        const char *start = lx->p;
        if (c == '0' && (lx->p[1] == 'x' || lx->p[1] == 'X')) {
            lx->p += 2;
            int64_t n = 0;
            bool any = false, overflow = false;
            for (int d; (d = hex_digit(*lx->p)) >= 0; lx->p++) {
                any = true;
                if (__builtin_mul_overflow(n, 16, &n) || __builtin_add_overflow(n, d, &n)) overflow = true;
            }
            if (!any) bad_value(lx, "Invalid number literal: %.*s", (int)(lx->p - start), start);
            if (overflow) bad_value(lx, "Integer literal too large: %.*s", (int)(lx->p - start), start);
            t.kind = L_INT;
            t.value = v_int(n);
            return t;
        }
        while (is_digit(*lx->p)) lx->p++;
        bool is_float = false;
        if (*lx->p == '.' && is_digit(lx->p[1])) {
            is_float = true;
            lx->p++;
            while (is_digit(*lx->p)) lx->p++;
        }
        if (*lx->p == 'e' || *lx->p == 'E') {
            const char *q = lx->p + 1;
            if (*q == '+' || *q == '-') q++;
            if (is_digit(*q)) {
                is_float = true;
                lx->p = q;
                while (is_digit(*lx->p)) lx->p++;
            }
        }
        int n = (int)(lx->p - start);
        Value v;
        if (!parse_number(start, (size_t)n, &v)) {
            if (is_float) bad_value(lx, "Float literal too large: %.*s", n, start);
            /* The smallest int's digits alone don't fit an int: the caller reads - and them as one */
            if (n == 19 && strncmp(start, "9223372036854775808", 19) == 0) {
                t.too_large = true;
                t.kind = L_INT;
                return t;
            }
            bad_value(lx, "Integer literal too large: %.*s", n, start);
        }
        t.kind = v.type == T_INT ? L_INT : L_FLOAT;
        t.value = v;
        return t;
    }

    if (c == '\'') {
        /* Single-quoted: raw, with only \' and \\ as escapes */
        lx->p++;
        Buf b = {0};
        while (*lx->p != '\'') {
            if (!*lx->p) bad_value(lx, "Unterminated string");
            if (*lx->p == '\\' && (lx->p[1] == '\'' || lx->p[1] == '\\')) lx->p++;
            buf_addc(&b, *lx->p++);
        }
        lx->p++;
        t.kind = L_STRING;
        t.value = v_str(buf_to_str(&b));
        return t;
    }
    if (c == '"') {
        lx->p++;
        Buf b = {0};
        while (*lx->p != '"') {
            if (!*lx->p) bad_value(lx, "Unterminated string");
            if ((*lx->p == '$' && (is_alpha(lx->p[1]) || lx->p[1] == '_'))
                || (*lx->p == '{' && (lx->p[1] == '$' || lx->p[1] == '@' || lx->p[1] == '#'))) {
                /* An interpolation: a string start, which is no value */
                free(b.data);
                bad_value(lx, "Bad value: unexpected STRING_START");
            }
            if (*lx->p != '\\') {
                buf_addc(&b, *lx->p++);
                continue;
            }
            char e = *++lx->p;
            if (!e) bad_value(lx, "Unterminated string");
            lx->p++;
            switch (e) {
            case 'n': buf_addc(&b, '\n'); break;
            case 't': buf_addc(&b, '\t'); break;
            case 'r': buf_addc(&b, '\r'); break;
            case 'v': buf_addc(&b, '\v'); break;
            case 'f': buf_addc(&b, '\f'); break;
            case 'e': buf_addc(&b, 0x1b); break;
            case '\\': case '"': case '$': case '{': buf_addc(&b, e); break;
            case '0':
                if (is_digit(*lx->p)) bad_value(lx, "Octal escapes are not supported: \\0%c (use \\x)", *lx->p);
                buf_addc(&b, '\0');
                break;
            case 'x': {
                int n = 0;
                while (n < 2 && hex_digit(lx->p[n]) >= 0) n++;
                if (n != 2) bad_value(lx, "Invalid escape \\x%.*s: expected two hex digits", n, lx->p);
                buf_addc(&b, (char)(hex_digit(lx->p[0]) * 16 + hex_digit(lx->p[1])));
                lx->p += 2;
                break;
            }
            case 'u': {
                const char *digits = lx->p + 1;
                int n = 0;
                if (*lx->p == '{') {
                    while (n < 7 && hex_digit(digits[n]) >= 0) n++;
                }
                if (*lx->p != '{' || digits[n] != '}' || n == 0 || n > 6) {
                    bad_value(lx, "Invalid escape \\u: expected \\u{...} with 1 to 6 hex digits");
                }
                uint32_t cp = 0;
                for (int i = 0; i < n; i++) cp = cp * 16 + (uint32_t)hex_digit(digits[i]);
                if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                    bad_value(lx, "Invalid escape \\u{%.*s}: not a Unicode code point", n, digits);
                }
                lx->p = digits + n + 1;
                add_utf8(&b, cp);
                break;
            }
            default:
                bad_value(lx, "Unknown escape sequence \\%c in string", e);
            }
        }
        lx->p++;
        t.kind = L_STRING;
        t.value = v_str(buf_to_str(&b));
        return t;
    }

    /* Anything else is a token no literal holds: name it as the lexer would */
    t.kind = L_OTHER;
    if (is_alpha(c) || c == '_') {
        const char *start = lx->p;
        while (is_word(*lx->p)) lx->p++;
        size_t n = (size_t)(lx->p - start);
        if (n == 4 && !strncmp(start, "true", 4)) t.kind = L_TRUE;
        else if (n == 5 && !strncmp(start, "false", 5)) t.kind = L_FALSE;
        else if (n == 4 && !strncmp(start, "null", 4)) t.kind = L_NULL;
        t.type = "IDENTIFIER";
        for (size_t i = 0; i < sizeof KEYWORDS / sizeof KEYWORDS[0]; i++) {
            if (strlen(KEYWORDS[i][0]) == n && !strncmp(KEYWORDS[i][0], start, n)) t.type = KEYWORDS[i][1];
        }
        return t;
    }
    if (c == '$' || c == '@') {
        if (!is_alpha(lx->p[1]) && lx->p[1] != '_') bad_value(lx, "Invalid variable name: %c", c);
        lx->p++;
        while (is_word(*lx->p)) lx->p++;
        t.type = c == '$' ? "VAR_IDENTIFIER" : "GLOBAL_VAR_IDENTIFIER";
        return t;
    }
    if (c == '#') {
        lx->p++;
        if (*lx->p == '#') {
            lx->p++;
            t.type = "PARENT";
        } else if (is_alpha(*lx->p) || *lx->p == '_') {
            while (is_word(*lx->p)) lx->p++;
            t.type = "HASH_IDENTIFIER";
        } else {
            t.type = "HASH";
        }
        return t;
    }
    if (c == '.' && (is_alpha(lx->p[1]) || lx->p[1] == '_')) {
        lx->p++;
        while (is_word(*lx->p)) lx->p++;
        t.type = "PROPERTY";
        return t;
    }
    for (size_t i = 0; i < sizeof OPERATORS / sizeof OPERATORS[0]; i++) {
        size_t n = strlen(OPERATORS[i][0]);
        if (!strncmp(lx->p, OPERATORS[i][0], n)) {
            lx->p += n;
            t.type = OPERATORS[i][1];
            return t;
        }
    }
    bad_value(lx, "Unexpected character '%c'", c);
}

static Value literal(LitLexer *lx, Lit t);

/* The items of a list or map literal, up to its closing bracket */
static Value items(LitLexer *lx, bool is_map) {
    LitKind end = is_map ? L_RBRACE : L_RBRACKET;
    /* Each level is a C frame, so a mutant nested millions deep would run off the stack; the
       compiler writes nothing this deep, its own parser stopping at the call depth first */
    if (++lx->depth > MAX_CALL_DEPTH) bad_value(lx, "Bad value: nested more than %d deep", MAX_CALL_DEPTH);
    List *l = is_map ? NULL : list_new(0);
    Map *m = is_map ? map_new() : NULL;
    for (Lit t = lit_next(lx); t.kind != end; t = lit_next(lx)) {
        Value v = literal(lx, t);
        if (is_map) {
            if (lit_next(lx).kind != L_ARROW) bad_value(lx, "Bad value: expected '=>'");
            if (v.type != T_INT && v.type != T_STRING) bad_value(lx, "Bad value: a key must be an int or a string");
            map_set(m, v, literal(lx, lit_next(lx)));
            decref(v);
        } else {
            list_push(l, v);
        }
        t = lit_next(lx);
        if (t.kind == end) break;
        if (t.kind != L_COMMA) bad_value(lx, "Bad value: expected ',' or the end of the literal");
    }
    lx->depth--;
    return is_map ? v_map(m) : v_list(l);
}

static const char *LIT_TYPES[] = {"EOF", "MINUS", "LEFT_BRACKET", "RIGHT_BRACKET", "LEFT_BRACE",
    "RIGHT_BRACE", "COMMA", "DOUBLE_ARROW", "INTEGER", "FLOAT", "STRING", "TRUE", "FALSE", "NULL"};

static Value literal(LitLexer *lx, Lit t) {
    if (t.kind == L_MINUS) {
        /* A number token, not a literal: - - 5 would negate a negation, and the smallest int
           (read through too_large, its digits not fitting) negated again overflows */
        Lit number = lit_next(lx);
        if (number.too_large) return v_int(INT64_MIN);
        if (number.kind == L_INT) return v_int(-number.value.i);   /* never the smallest int */
        if (number.kind == L_FLOAT) return v_float(-number.value.f);
        bad_value(lx, "Bad value: - takes a number");
    }
    if (t.too_large) bad_value(lx, "Integer literal too large: 9223372036854775808");
    switch (t.kind) {
    case L_LBRACKET: return items(lx, false);
    case L_LBRACE: return items(lx, true);
    case L_INT:
    case L_FLOAT:
    case L_STRING: return t.value;
    case L_TRUE: return v_bool(true);
    case L_FALSE: return v_bool(false);
    case L_NULL: return v_null();
    case L_OTHER: bad_value(lx, "Bad value: unexpected %s", t.type);
    default: bad_value(lx, "Bad value: unexpected %s", LIT_TYPES[t.kind]);
    }
}

/* A value written as a GazLang literal: the whole of text */
static Value read_value(const char *text) {
    LitLexer lx = {text, text, 0};
    Value v = literal(&lx, lit_next(&lx));
    if (lit_next(&lx).kind != L_EOF) bad_value(&lx, "Bad value '%s'", text);
    return v;
}

/* ---- Paths ----------------------------------------------------------------------------- */

/* The working directory, read once per load: getcwd() walks the file system each time, and
   doing it for every @ line was nearly all of the time loading the compiler took */
static char cwd[PATH_MAX];
static bool have_cwd;

static Str *absolute_path(const char *path) {
    /* Made absolute and normalised as text: the file may not exist */
    Buf full = {0};
    if (path[0] != '/') {
        if (have_cwd) buf_adds(&full, cwd);
        buf_addc(&full, '/');
    }
    buf_adds(&full, path);
    char **parts = xmalloc((full.len / 2 + 2) * sizeof(char *));
    int n = 0;
    for (char *p = strtok(full.data, "/"); p; p = strtok(NULL, "/")) {
        if (!strcmp(p, "..")) {
            if (n) n--;
        } else if (strcmp(p, ".")) {
            parts[n++] = p;
        }
    }
    Buf out = {0};
    if (n == 0) buf_addc(&out, '/');
    for (int i = 0; i < n; i++) {
        buf_addc(&out, '/');
        buf_adds(&out, parts[i]);
    }
    free(parts);
    free(full.data);
    return buf_to_str(&out);
}

/* A source path as the parser shows it: relative to the working directory when it is under it */
static Str *display_path(Str *file) {
    Buf joined = {0};
    if (file->data[0] != '/') {
        buf_add_str(&joined, base_dir);
        buf_addc(&joined, '/');
    }
    buf_add_str(&joined, file);
    Str *path = absolute_path(joined.data);
    free(joined.data);
    Str *shown = path;
    if (have_cwd) {
        size_t n = strlen(cwd);
        if (path->len > n + 1 && !strncmp(path->data, cwd, n) && path->data[n] == '/') {
            shown = str_intern(path->data + n + 1, path->len - n - 1);
        }
    }
    if (shown == path) shown = str_intern(path->data, path->len);
    decref(v_str(path));
    return shown;
}

static bool is_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* A write path like [k].total[], or .log..= to append to what it reaches; an element path must
   end at [k] and has no [] or ..= */
static Path *read_path(const char *text, bool element) {
    size_t len = strlen(text);
    Path *path = xcalloc(1, sizeof(Path) + (len + 1) * sizeof(PathStep));
    const char *p = text, *end = text + len;
    if (!element && len >= 3 && !strcmp(end - 3, "..=")) {
        path->concat = true;
        end -= 3;
    }
    while (p < end) {
        PathStep *step = &path->steps[path->nsteps];
        if (!strncmp(p, "[k]", 3)) {
            step->kind = S_KEY;
            path->nkeys++;
            p += 3;
        } else if (!strncmp(p, "[]", 2) && !element) {
            step->kind = S_APPEND;
            p += 2;
        } else if (*p == '.' && p + 1 < end && is_word_char(p[1])) {
            const char *start = ++p;
            while (p < end && is_word_char(*p)) p++;
            step->kind = S_FIELD;
            step->name = str_intern(start, (size_t)(p - start));
        } else {
            fail("Bad path '%s'", text);
        }
        path->nsteps++;
    }
    /* A static field is appended to with no steps at all (..=); an append step can't be */
    if ((path->nsteps == 0 && !path->concat) || (element && path->steps[path->nsteps - 1].kind != S_KEY)
        || (path->concat && path->nsteps && path->steps[path->nsteps - 1].kind == S_APPEND)) {
        fail("Bad path '%s'", text);
    }
    return path;
}

/* ---- Blocks ---------------------------------------------------------------------------- */

/*
 * An instruction by name, or -1. Every line of code asks, so the names are hashed into a table
 * once (open addressing: a name's slot is its hash, or the next free one after it), and a lookup
 * is one hash and, nearly always, one strcmp. The table holds an op plus one, 0 being empty.
 */
#define OP_TABLE 512
_Static_assert(OP_COUNT * 2 <= OP_TABLE, "the instruction table must stay at most half full");

/* FNV-1a, which is enough to spread a hundred upper-case names */
static uint32_t name_hash(const char *name) {
    uint32_t h = 2166136261u;
    for (const char *p = name; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h;
}

static int op_find(const char *name) {
    static int table[OP_TABLE];
    static bool built;
    if (!built) {
        for (int op = 0; op < OP_COUNT; op++) {
            uint32_t j = name_hash(INFO[op].name) % OP_TABLE;
            while (table[j]) j = (j + 1) % OP_TABLE;
            table[j] = op + 1;
        }
        built = true;
    }
    for (uint32_t j = name_hash(name) % OP_TABLE; table[j]; j = (j + 1) % OP_TABLE) {
        if (!strcmp(INFO[table[j] - 1].name, name)) return table[j] - 1;
    }
    return -1;
}

/*
 * An @ line: the file as it is shown, and the line. Consecutive @ lines nearly always name the
 * same file, so the last literal and what it gave are kept, and a literal written the same way
 * again isn't read again. start_reading() forgets them, since a path is shown by where the
 * bytecode file is.
 */
static Buf last_literal;
static Str *last_file;

static void read_location(Words *w, Str **file, int *line) {
    if (w->n == 2) {
        *file = NULL;
        *line = count(w->w[1]);
        return;
    }
    if (w->n != 3 || w->w[1][0] != '"') fail("Expected @ \"file\" line or @ line");
    if (!last_file || strcmp(last_literal.data, w->w[1])) {
        Value v = read_value(w->w[1]);
        if (v.type != T_STRING) fail("Expected @ \"file\" line");
        last_file = v.s->data[0] == '<' ? str_intern(v.s->data, v.s->len) : display_path(v.s);
        decref(v);
        last_literal.len = 0;
        buf_adds(&last_literal, w->w[1]);
    }
    *file = last_file;
    *line = count(w->w[2]);
}

/* The instructions of a block, up to the next block or the end of the file */
static void read_code(Block *b) {
    int cap = 16;
    b->raw = xmalloc(cap * sizeof(RawInstr));
    Str *file = NULL;
    int line = 0;
    char *text;
    while ((text = next_line())) {
        Words w;
        split_words(text, &w);
        if (!strcmp(w.w[0], "@")) {
            read_location(&w, &file, &line);
            continue;
        }
        int op = op_find(w.w[0]);
        if (op < 0) {
            /* A lowercase word starts the next block; anything else is meant to be an instruction */
            if (w.w[0][0] >= 'a' && w.w[0][0] <= 'z') {
                at_line--;
                return;
            }
            fail("Unknown instruction '%s'", w.w[0]);
        }
        if (b->kind == B_INTERFACE) fail("An interface has no code, but '%s' is an instruction", w.w[0]);
        if (b->is_enum) fail("An enum has no code, since nothing constructs one, but '%s' is an instruction", w.w[0]);
        const InstrInfo *info = &INFO[op];
        RawInstr r = {0};
        r.op = op;
        r.file = file;
        r.line = line;
        bool has_value = false;
        for (int i = 0; i < info->nargs; i++) {
            const char *arg = word(&w, i + 1);
            switch (info->kinds[i]) {
            case K_SLOT: case K_GLOBAL: case K_STATIC: case K_CAPTURE: case K_COUNT: case K_LAMBDA:
                r.ints[i] = count(arg);
                break;
            case K_VALUE:
                has_value = true;
                r.value = read_value(strchr(text, ' ') ? strchr(text, ' ') + 1 : text + 1);
                break;
            case K_PATH:
                r.path = read_path(arg, false);
                break;
            case K_ELEMENT_PATH:
                r.path = read_path(arg, true);
                break;
            default:
                r.names[i] = intern(arg);
            }
        }
        if (w.n != info->nargs + 1 && !has_value) {
            fail("%s takes %d argument%s", info->name, info->nargs, info->nargs == 1 ? "" : "s");
        }
        r.text = text;
        if (b->nraw == cap) b->raw = xrealloc(b->raw, (cap *= 2) * sizeof(RawInstr));
        b->raw[b->nraw++] = r;
    }
}

static void read_arity(Words *w, int from, int *lo, int *hi) {
    if (w->n - from != 2) fail("Expected an arity, written as fewest then most");
    *lo = count(w->w[from]);
    *hi = count(w->w[from + 1]);
    if (*lo > *hi) fail("An arity of %d to %d takes nothing", *lo, *hi);
}

/* What a member escapes, from the word after its declarer: nothing said means its kind's own */
static Vis read_vis(Words *w, int at) {
    if (w->n <= at) return V_OWN;
    if (!strcmp(w->w[at], "pub")) return V_PUB;
    if (!strcmp(w->w[at], "kin")) return V_KIN;
    fail("Expected 'pub' or 'kin' but found '%s'", w->w[at]);
    return V_OWN;
}

static bool is_vis_word(const char *word) { return !strcmp(word, "pub") || !strcmp(word, "kin"); }

/* The type_of() names a type may be made of, and the tag each one checks a value against */
static const struct { const char *name; Type type; } TYPE_WORDS[] = {
    {"int", T_INT}, {"float", T_FLOAT}, {"string", T_STRING}, {"bool", T_BOOL}, {"null", T_NULL},
    {"list", T_LIST}, {"map", T_MAP}, {"function", T_FUNCTION}, {"kind", T_KIND}, {"object", T_OBJECT},
    {"socket", T_SOCKET}, {"db", T_DB}, {"file", T_FILE},
};

/* The parts of a type's text, split on |: a part that is none of the words above names a kind */
typedef struct { Str *parts[64]; int n; } TypeParts;

static void split_type(Str *text, TypeParts *out) {
    out->n = 0;
    const char *p = text->data, *end = text->data + text->len;
    while (p <= end) {
        const char *bar = memchr(p, '|', (size_t)(end - p));
        if (!bar) bar = end;
        if (bar == p || out->n == 64) fail_at(false, "Bad type '%s'", text->data);
        out->parts[out->n++] = str_intern(p, (size_t)(bar - p));
        p = bar + 1;
    }
}

static int type_word(Str *part) {
    for (size_t i = 0; i < sizeof TYPE_WORDS / sizeof *TYPE_WORDS; i++) {
        if (!strcmp(TYPE_WORDS[i].name, part->data)) return (int)i;
    }
    return -1;
}

static Vis *push_vis(Vis *vis, int *n, Vis one) {
    vis = xrealloc(vis, (size_t)(*n + 1) * sizeof(Vis));
    vis[(*n)++] = one;
    return vis;
}

static Str **push_name(Str **names, int *n, Str *name) {
    names = xrealloc(names, (size_t)(*n + 1) * sizeof(Str *));
    names[(*n)++] = name;
    return names;
}

/* Where a line's text goes on after its first n words and the spaces after them */
static const char *after_words(const char *line, int n) {
    const char *p = line;
    for (int i = 0; i < n; i++) {
        while (*p && !is_space(*p)) p++;
        while (*p && is_space(*p)) p++;
    }
    return p;
}

/* A case of an enum: its name, then its value as a literal when the enum has values, which must
   be of their type. No two cases share a name or a value, since a value finds its case. */
static void read_case(Block *b, const char *line, Words *w) {
    Str *name = intern(word(w, 1));
    Value value = w->n > 2 ? read_value(after_words(line, 2)) : v_unset();
    const char *kind = b->name->data;
    if (b->backing && value.type == T_UNSET) fail("Case %s of enum %s has no value, but its cases are %s", name->data, kind, b->backing->data);
    if (!b->backing && value.type != T_UNSET) fail("Case %s of enum %s has a value, but the enum has none", name->data, kind);
    if (b->backing && strcmp(type_name(value), b->backing->data)) {
        fail("Case %s of enum %s is %s, but its cases are %s", name->data, kind, type_name(value), b->backing->data);
    }
    for (int i = 0; i < b->ncases; i++) {
        if (b->case_names[i] == name) fail("Enum %s has case %s twice", kind, name->data);
        bool same;
        if (b->backing && values_equal(b->case_values[i], value, &same) && same) {
            fail("Cases %s and %s of enum %s have the same value", b->case_names[i]->data, name->data, kind);
        }
    }
    b->case_values = xrealloc(b->case_values, (size_t)(b->ncases + 1) * sizeof(Value));
    b->case_values[b->ncases] = value;
    b->case_names = push_name(b->case_names, &b->ncases, name);
}

/* The namespace a name is in, interned: the part before its first ::, or "" for the root's (a
   namespace has one part, so q::K::s and q::K.m are q's), and "" for no name at all (top) */
static Str *namespace_of(Str *name) {
    if (!name) return intern("");
    const char *colons = strstr(name->data, "::");
    return colons ? str_intern(name->data, (size_t)(colons - name->data)) : intern("");
}

static Block *read_block(const char *header) {
    Words w;
    split_words(header, &w);
    Block *b = xcalloc(1, sizeof(Block));
    b->self = -1;
    b->line_no = at_line;
    const char *block_word = w.w[0];
    char key[64];
    /* "in Kind" says which kind the code is written in, and "ns N" which namespace, where the
       block's own name can't: take them off before the checks below, which count the words a
       header has */
    Str *ns = NULL;
    if (w.n >= 3 && !strcmp(w.w[w.n - 2], "in")) {
        b->owner_name = intern(w.w[w.n - 1]);
        w.n -= 2;
    }
    /* "ns N" only where nothing else can say the namespace: top, and a lambda outside every
       kind. Anywhere else a block could claim a namespace its name doesn't give it, and reach a
       constructor that isn't pub (and an enum named ns would lose its name) */
    bool may_say_ns = !strcmp(block_word, "top") || (!strcmp(block_word, "lambda") && !b->owner_name);
    if (may_say_ns && w.n >= 3 && !strcmp(w.w[w.n - 2], "ns")) {
        ns = intern(w.w[w.n - 1]);
        w.n -= 2;
    }
    if (!strcmp(block_word, "top")) {
        b->kind = B_TOP;
        if (w.n != 1) fail("Expected 'top' on its own");
        b->key = intern("");
    } else if (!strcmp(block_word, "fn")) {
        b->kind = B_FN;
        b->name = intern(w.n > 1 ? w.w[1] : "");
        read_arity(&w, 2, &b->lo, &b->hi);
        b->key = b->name;
        if (!b->owner_name) {
            const char *dot = strrchr(b->name->data, '.');
            if (dot) b->owner_name = str_intern(b->name->data, (size_t)(dot - b->name->data));
        }
    } else if (!strcmp(block_word, "kind") || !strcmp(block_word, "abstract") || !strcmp(block_word, "final") || !strcmp(block_word, "readonly")) {
        b->kind = B_KIND;
        /* [abstract | final] [readonly] kind Name: the words before kind, in that order */
        int from = 0;
        b->is_abstract = !strcmp(w.w[from], "abstract");
        b->is_final = !strcmp(w.w[from], "final");
        if (b->is_abstract || b->is_final) from++;
        b->is_readonly = from < w.n && !strcmp(w.w[from], "readonly");
        if (b->is_readonly) from++;
        if (from > 0) {
            if (from >= w.n || strcmp(w.w[from], "kind")) fail("Expected '%s kind'", w.w[from - 1]);
        }
        from++;
        int rest = w.n - from;
        if (rest != 0 && rest != 1 && !(rest == 3 && !strcmp(w.w[from + 1], "extends"))) {
            fail("Expected 'kind Name' or 'kind Name extends Parent'");
        }
        if (rest == 0) fail("Unexpected end of line");
        b->name = intern(w.w[from]);
        b->parent = rest == 3 ? intern(w.w[from + 2]) : NULL;
        Buf k = {0};
        buf_adds(&k, "new ");
        buf_add_str(&k, b->name);
        b->key = str_intern(k.data, k.len);
        free(k.data);
    } else if (!strcmp(block_word, "enum")) {
        /* A kind whose cases are its only objects: a record, and no code (see check_enum()) */
        b->kind = B_KIND;
        b->is_enum = true;
        if (w.n < 2 || w.n > 3 || b->owner_name) fail("Expected 'enum Name', or 'enum Name string' or 'enum Name int' for one with values");
        b->name = intern(w.w[1]);
        if (w.n == 3) {
            if (strcmp(w.w[2], "string") && strcmp(w.w[2], "int")) fail("An enum's values are string or int, not '%s'", w.w[2]);
            b->backing = intern(w.w[2]);
        }
        Buf k = {0};
        buf_adds(&k, "new ");
        buf_add_str(&k, b->name);
        b->key = str_intern(k.data, k.len);
        free(k.data);
    } else if (!strcmp(block_word, "interface")) {
        /* A record and nothing else: the methods an implementer must have */
        b->kind = B_INTERFACE;
        if (w.n != 2 || b->owner_name) fail("Expected 'interface Name'");
        b->name = intern(w.w[1]);
        Buf k = {0};
        buf_adds(&k, "interface ");
        buf_add_str(&k, b->name);
        b->key = str_intern(k.data, k.len);
        free(k.data);
    } else if (!strcmp(block_word, "lambda")) {
        b->kind = B_LAMBDA;
        b->index = count(w.n > 1 ? w.w[1] : "");
        read_arity(&w, 2, &b->lo, &b->hi);
        snprintf(key, sizeof key, "->%d", b->index);
        b->key = intern(key);
    } else {
        fail("Unknown block '%s'", block_word);
    }

    /* The record lines a kind or lambda block carries, then its locals */
    for (;;) {
        char *line = next_line();
        if (!line) fail("Expected 'locals'");
        split_words(line, &w);
        const char *first = w.w[0];
        if (!strcmp(first, "field") && b->kind == B_KIND) {
            Str *name = intern(word(&w, 1)), *declarer = intern(word(&w, 2));
            /* Then what it escapes, if said, then readonly, if it is, then its type, if it has one */
            int at = 3;
            Vis vis = V_OWN;
            if (w.n > at && is_vis_word(w.w[at])) vis = read_vis(&w, at++);
            bool readonly = w.n > at && !strcmp(w.w[at], "readonly");
            if (readonly) at++;
            Str *type = w.n > at ? intern(w.w[at++]) : NULL;
            if (w.n > at) fail("Expected the end of the line after field %s's type but found '%s'", name->data, w.w[at]);
            int n = b->nfields;
            b->field_names = push_name(b->field_names, &n, name);
            n = b->nfields;
            b->field_vis = push_vis(b->field_vis, &n, vis);
            n = b->nfields;
            b->field_readonly = xrealloc(b->field_readonly, (size_t)(n + 1) * sizeof(bool));
            b->field_readonly[n] = readonly;
            b->field_type_texts = push_name(b->field_type_texts, &n, type);
            b->field_declarers = push_name(b->field_declarers, &b->nfields, declarer);
        } else if (!strcmp(first, "static") && b->kind == B_KIND) {
            /* A static field this kind declares with a type; one without needs no line */
            Str *name = intern(word(&w, 1)), *type = intern(word(&w, 2));
            if (w.n > 3) fail("Expected the end of the line after static %s's type but found '%s'", name->data, w.w[3]);
            int n = b->nstatic_types;
            b->static_names = push_name(b->static_names, &n, name);
            b->static_type_texts = push_name(b->static_type_texts, &b->nstatic_types, type);
        } else if (!strcmp(first, "method") && b->kind == B_KIND) {
            Str *name = intern(word(&w, 1)), *definer = intern(word(&w, 2));
            /* local, last on the constructor's line: it reaches only its kind's namespace */
            if (w.n > 4 && !strcmp(w.w[w.n - 1], "local")) {
                if (strcmp(name->data, "_")) fail("Only the constructor's line says local, not method %s's", name->data);
                b->constructor_local = true;
                w.n--;
            }
            /* final, last, after the marker it needs: a method its kind's own is never overridden */
            bool final = w.n > 4 && !strcmp(w.w[w.n - 1], "final");
            int words = final ? w.n - 1 : w.n;
            /* The declarer, when an override made it differ from the definer */
            Str *declarer = words > 4 ? intern(w.w[4]) : definer;
            if (words > 5) fail("Expected the end of the line after method %s but found '%s'", name->data, w.w[5]);
            int n = b->nmethods;
            b->method_names = push_name(b->method_names, &n, name);
            n = b->nmethods;
            b->method_final = xrealloc(b->method_final, (size_t)(n + 1) * sizeof(bool));
            b->method_final[n] = final;
            b->method_vis = push_vis(b->method_vis, &n, words > 3 ? read_vis(&w, 3) : V_OWN);
            n = b->nmethods;
            b->method_declarers = push_name(b->method_declarers, &n, declarer);
            b->method_definers = push_name(b->method_definers, &b->nmethods, definer);
        } else if (!strcmp(first, "with") && b->kind == B_KIND && !b->is_enum) {
            /* What with copies each constructor parameter from, checked once the kinds are built */
            if (b->has_with) fail("Kind %s has a second 'with' line", b->name->data);
            b->has_with = true;
            for (int i = 1; i < w.n; i++) b->with_names = push_name(b->with_names, &b->nwith, intern(w.w[i]));
        } else if (!strcmp(first, "implements") && b->kind == B_KIND) {
            if (w.n != 2) fail("Expected 'implements Interface'");
            b->implements = push_name(b->implements, &b->nimplements, intern(w.w[1]));
        } else if (!strcmp(first, "method") && b->kind == B_INTERFACE) {
            /* A method an implementer must have, pub, and the arity it must accept */
            Str *name = intern(word(&w, 1));
            int lo, hi;
            read_arity(&w, 2, &lo, &hi);
            b->sig_lo = xrealloc(b->sig_lo, (size_t)(b->nsigs + 1) * sizeof(int));
            b->sig_hi = xrealloc(b->sig_hi, (size_t)(b->nsigs + 1) * sizeof(int));
            b->sig_lo[b->nsigs] = lo;
            b->sig_hi[b->nsigs] = hi;
            b->sig_names = push_name(b->sig_names, &b->nsigs, name);
        } else if (!strcmp(first, "case") && b->is_enum) {
            read_case(b, line, &w);
        } else if (!strcmp(first, "capture") && b->kind == B_LAMBDA) {
            const char *where = word(&w, 2);
            if (strcmp(where, "local") && strcmp(where, "captured")) fail("Expected 'local' or 'captured'");
            b->captures = push_name(b->captures, &b->ncaptures, intern(word(&w, 1)));
            b->map = xrealloc(b->map, (size_t)(b->nmap + 1) * sizeof(*b->map));
            b->map[b->nmap].from_closure = !strcmp(where, "captured");
            b->map[b->nmap].outer = count(word(&w, 3));
            b->map[b->nmap].inner = b->ncaptures - 1;
            b->nmap++;
        } else if (!strcmp(first, "self") && b->kind == B_LAMBDA) {
            Str *name = intern(word(&w, 1));
            b->self = -1;
            for (int i = 0; i < b->ncaptures; i++) {
                if (b->captures[i] == name) {
                    b->self = i;
                    break;
                }
            }
            if (b->self < 0) fail("%s is not captured", name->data);
        } else if (!strcmp(first, "locals")) {
            for (int i = 1; i < w.n; i++) b->locals = push_name(b->locals, &b->nlocals, intern(w.w[i]));
            /* Arguments are slots 0 to argc - 1, and a named call reads each parameter's name
               from locals up to the most the arity takes, so the arity can't take more */
            if ((b->kind == B_FN || b->kind == B_LAMBDA) && b->hi > b->nlocals) {
                fail("An arity of up to %d arguments needs as many locals, not %d", b->hi, b->nlocals);
            }
            break;
        } else {
            fail("Expected 'locals'");
        }
    }

    read_code(b);
    b->ns = ns ? ns : namespace_of(b->owner_name ? b->owner_name : b->name);
    return b;
}

/* ---- Checking -------------------------------------------------------------------------- */

static Program *prog;

static Function *find_function(Str *name) {
    for (int i = prog->nfunctions - 1; i >= 0; i--) {
        if (prog->functions[i].name == name) return &prog->functions[i];
    }
    return NULL;
}

static Kind *find_kind(Str *name) {
    for (int i = prog->nkinds - 1; i >= 0; i--) {
        if (prog->kinds[i].name == name) return &prog->kinds[i];
    }
    return NULL;
}

static Kind *find_interface(Str *name) {
    for (int i = 0; i < prog->ninterfaces; i++) {
        if (prog->interfaces[i].name == name) return &prog->interfaces[i];
    }
    return NULL;
}

/* What a type or PUSH_KIND may name: a kind, or an interface */
static Kind *find_kind_or_interface(Str *name) {
    Kind *c = find_kind(name);
    return c ? c : find_interface(name);
}

static Lambda *find_lambda(int index) {
    for (int i = prog->nlambdas - 1; i >= 0; i--) {
        if (prog->lambdas[i].index == index) return &prog->lambdas[i];
    }
    return NULL;
}

static Str *method_key(Str *cls, Str *method) {
    Buf k = {0};
    buf_add_str(&k, cls);
    buf_addc(&k, '.');
    buf_add_str(&k, method);
    Str *key = str_intern(k.data, k.len);
    free(k.data);
    return key;
}

/* Every part of a type's text is a type_of() name, or a kind or interface the file declares */
static void check_type_text(Str *text, const char *where) {
    TypeParts parts;
    split_type(text, &parts);
    for (int i = 0; i < parts.n; i++) {
        if (type_word(parts.parts[i]) < 0 && !find_kind_or_interface(parts.parts[i])) {
            fail_at(false, "Undefined kind '%s' in type '%s' %s", parts.parts[i]->data, text->data, where);
        }
    }
}

/* A type's text as the VM checks it: a tag per alternative, or the kind an alternative names */
static TypeSpec *read_type(Str *text) {
    TypeParts parts;
    split_type(text, &parts);
    TypeSpec *t = xcalloc(1, sizeof(TypeSpec) + (size_t)parts.n * sizeof t->alts[0]);
    t->text = text;
    t->n = parts.n;
    for (int i = 0; i < parts.n; i++) {
        int w = type_word(parts.parts[i]);
        t->alts[i].type = w >= 0 ? TYPE_WORDS[w].type : T_OBJECT;
        t->alts[i].kind = w >= 0 ? NULL : find_kind_or_interface(parts.parts[i]);
    }
    return t;
}

/* A kind's record: its parent, the kind each field is declared by, and the block each method runs */
static void check_record(Block *b) {
    const char *name = b->name->data;
    char where[300];
    if (b->parent && !find_kind(b->parent)) fail_at(false, "Undefined kind '%s' in kind %s", b->parent->data, name);
    for (int i = 0; i < b->nfields; i++) {
        if (!find_kind(b->field_declarers[i])) {
            fail_at(false, "Field %s is declared by undefined kind '%s' in kind %s", b->field_names[i]->data, b->field_declarers[i]->data, name);
        }
        if (b->field_type_texts[i]) {
            snprintf(where, sizeof where, "of field %s in kind %s", b->field_names[i]->data, name);
            check_type_text(b->field_type_texts[i], where);
        }
    }
    for (int i = 0; i < b->nstatic_types; i++) {
        snprintf(where, sizeof where, "of static field %s in kind %s", b->static_names[i]->data, name);
        check_type_text(b->static_type_texts[i], where);
    }
    for (int i = 0; i < b->nmethods; i++) {
        if (!find_kind(b->method_definers[i])) {
            fail_at(false, "Method %s runs undefined kind '%s' in kind %s", b->method_names[i]->data, b->method_definers[i]->data, name);
        } else if (!find_function(method_key(b->method_definers[i], b->method_names[i]))) {
            fail_at(false, "Method %s has no block %s.%s in kind %s", b->method_names[i]->data, b->method_definers[i]->data, b->method_names[i]->data, name);
        }
        if (!find_kind(b->method_declarers[i])) {
            fail_at(false, "Method %s is declared by undefined kind '%s' in kind %s", b->method_names[i]->data, b->method_declarers[i]->data, name);
        }
    }
    for (int i = 0; i < b->nimplements; i++) {
        if (!find_interface(b->implements[i])) fail_at(false, "Undefined interface '%s' in kind %s", b->implements[i]->data, name);
        for (int j = 0; j < i; j++) {
            if (b->implements[j] == b->implements[i]) fail_at(false, "Kind %s implements %s twice", name, b->implements[i]->data);
        }
    }
}

/* An interface's record: one name, which no kind or other interface has, and each method once */
static void check_interface(Block *b) {
    const char *name = b->name->data;
    if (find_kind(b->name)) fail_at(false, "%s is both a kind and an interface", name);
    if (find_interface(b->name) != &prog->interfaces[b->index]) fail_at(false, "Interface %s is declared twice", name);
    for (int i = 0; i < b->nsigs; i++) {
        for (int j = 0; j < i; j++) {
            if (b->sig_names[j] == b->sig_names[i]) fail_at(false, "Interface %s names method %s twice", name, b->sig_names[i]->data);
        }
    }
}

/* The record of the kind a name means, which is the last kind block of that name, as find_kind()
   finds the last kind: what says, before the kinds are built, whether it is an enum */
static Block *kind_block(Str *name) {
    for (int i = prog->nblocks - 1; i >= 0; i--) {
        if (prog->blocks[i]->kind == B_KIND && prog->blocks[i]->name == name) return prog->blocks[i];
    }
    return NULL;
}

/* Which static slots hold a case of an enum, which nothing may store into: worked out while the
   file is checked (find_case_slots()) */
static bool *case_slot;

/* Each case of an enum is kept in the static slot the statics line names Enum::Case, which the
   loader fills before the program runs. Two names can spell one slot (enum a::E's case B and
   enum a's case E::B are both a::E::B), so a slot a case already has is refused for another. */
static void find_case_slots(Block *b) {
    if (kind_block(b->name) != b) fail_at(false, "Enum %s is declared twice", b->name->data);
    b->case_slots = xmalloc((size_t)b->ncases * sizeof(int) + 1);
    for (int c = 0; c < b->ncases; c++) {
        Buf full = {0};
        buf_add_str(&full, b->name);
        buf_adds(&full, "::");
        buf_add_str(&full, b->case_names[c]);
        Str *key = str_intern(full.data, full.len);
        free(full.data);
        b->case_slots[c] = -1;
        for (int i = 0; i < prog->nstatics; i++) {
            if (prog->statics[i] == key) b->case_slots[c] = i;
        }
        if (b->case_slots[c] < 0) fail_at(false, "Case %s has no slot in the statics line", key->data);
        if (case_slot[b->case_slots[c]]) fail_at(false, "Case %s shares its slot with another enum's case", key->data);
        case_slot[b->case_slots[c]] = true;
    }
}

/* The last block with that key: a later block with a key replaces an earlier one */
static Block *block_by_key(Str *key) {
    for (int i = prog->nblocks - 1; i >= 0; i--) {
        if (prog->blocks[i]->key == key) return prog->blocks[i];
    }
    return NULL;
}

/* Mark the blocks that can run without an object: the top level, the functions, a method called
   or pushed as a function, and a lambda made in any of these. A key is marked through its last
   block, then every block with it. */
static void mark_objectless(void) {
    int nmethods = 0;
    for (int i = 0; i < prog->nblocks; i++) nmethods += prog->blocks[i]->nmethods;
    Str **methods = xmalloc((size_t)nmethods * sizeof(Str *) + 1);
    nmethods = 0;
    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        for (int m = 0; m < b->nmethods; m++) methods[nmethods++] = method_key(b->method_definers[m], b->method_names[m]);
    }

    /* Each key is pushed once, when it is marked, so the list never holds more than the blocks */
    Block **work = xmalloc((size_t)prog->nblocks * sizeof(Block *));
    int nwork = 0;
    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        bool root = b->kind == B_TOP || b->kind == B_FN;
        for (int m = 0; root && b->kind == B_FN && m < nmethods; m++) root = methods[m] != b->name;
        b = root ? block_by_key(b->key) : NULL;
        if (b && !b->objectless) b->objectless = true, work[nwork++] = b;
    }
    while (nwork) {
        Block *b = work[--nwork];
        for (int i = 0; i < b->nraw; i++) {
            RawInstr *r = &b->raw[i];
            Block *reached = NULL;
            if (r->op == OP_CALL || r->op == OP_PUSH_FN) {
                Function *f = find_function(r->names[0]);
                reached = f ? f->block : NULL;
            } else if (r->op == OP_MAKE_CLOSURE) {
                Lambda *l = find_lambda(r->ints[0]);
                reached = l ? l->block : NULL;
            }
            if (reached && !reached->objectless) reached->objectless = true, work[nwork++] = reached;
        }
    }
    for (int i = 0; i < prog->nblocks; i++) prog->blocks[i]->objectless = block_by_key(prog->blocks[i]->key)->objectless;
    free(methods);
    free(work);
}

/* A path to walk: where, how deep the stack is, how many try handlers are open, and the
   innermost one's floor (an index into the walk's floors, -1 with none open) */
typedef struct { int position, height, tries, floor; } Work;

/* A try handler's floor: the stack's height at its TRY, which nothing inside it may pop
   below, since an error unwinds to that height and pushes itself there, and a stack already
   lower would start the handler shallower than the walk said. Each links to the floor of the
   handler around it, so one path's chain is shared by every path that forks from it. */
typedef struct { int height, outer; } Floor;

/* Whether two chains of floors are the same heights, innermost first */
static bool same_floors(const Floor *floors, int a, int b) {
    while (a >= 0 && b >= 0 && a != b) {
        if (floors[a].height != floors[b].height) return false;
        a = floors[a].outer;
        b = floors[b].outer;
    }
    /* Met, or one chain ran out first */
    return a == b;
}

/* A label's position in a block's raw instructions, its last definition if it has several, or
   -1. Names are interned, so the table is keyed by the pointer. Built on the first lookup: a
   search of the whole block per jump was most of what loading the compiler took. */
static int find_label(Block *b, Str *name) {
    if (!b->label_cap) {
        int n = 0;
        for (int i = 0; i < b->nraw; i++) n += b->raw[i].op == OP_LABEL;
        b->label_cap = 8;
        while (b->label_cap < n * 2) b->label_cap *= 2;
        b->label_names = xcalloc((size_t)b->label_cap, sizeof(Str *));
        b->label_at = xmalloc((size_t)b->label_cap * sizeof(int));
        for (int i = 0; i < b->nraw; i++) {
            if (b->raw[i].op != OP_LABEL) continue;
            Str *label = b->raw[i].names[0];
            size_t j = ((uintptr_t)label >> 4) & (size_t)(b->label_cap - 1);
            while (b->label_names[j] && b->label_names[j] != label) j = (j + 1) & (size_t)(b->label_cap - 1);
            b->label_names[j] = label;
            b->label_at[j] = i;
        }
    }
    size_t j = ((uintptr_t)name >> 4) & (size_t)(b->label_cap - 1);
    for (; b->label_names[j]; j = (j + 1) & (size_t)(b->label_cap - 1)) {
        if (b->label_names[j] == name) return b->label_at[j];
    }
    return -1;
}

/* How many arguments a call instruction takes, or -1 if it isn't one an UNSET_ARG may feed: a
   call that runs GazLang code, never a builtin, which reads every argument as a value */
static int call_count(RawInstr *r) {
    switch (r->op) {
    case OP_CALL: case OP_NEW: return r->ints[1];
    case OP_CALL_METHOD: return r->ints[0];
    case OP_CALL_PARENT: return r->ints[2];
    default: return -1;
    }
}

/*
 * An UNSET_ARG puts a skipped argument's unset slot in, and an unset value read as anything but
 * an argument would be a value no instruction expects. So the ones before a call come straight
 * before it, each deeper than the last (the highest slot first, so none moves another), and the
 * call takes every one: nothing runs while an unset value is on the stack, and no walk of the
 * stack needs to know which values are unset.
 */
static void check_unset_arg(Block *b, int position, int height, const char *where) {
    RawInstr *r = &b->raw[position];
    int depth = r->ints[0];
    if (depth > height) {
        fail_at(false, "UNSET_ARG %d reaches below the stack, which is %d deep, at instruction %d in %s", depth, height, position, where);
    }
    RawInstr *next = position + 1 < b->nraw ? &b->raw[position + 1] : NULL;
    if (next && next->op == OP_UNSET_ARG) {
        if (next->ints[0] <= depth) {
            fail_at(false, "UNSET_ARG %d follows UNSET_ARG %d at instruction %d in %s: each must be deeper than the last", next->ints[0], depth, position + 1, where);
        }
        return;
    }
    int count = next ? call_count(next) : -1;
    if (count < 0) {
        fail_at(false, "UNSET_ARG at instruction %d isn't followed by a call to GazLang code in %s", position, where);
    }
    if (depth >= count) {
        fail_at(false, "UNSET_ARG %d is below the %d arguments of %s at instruction %d in %s", depth, count, INFO[next->op].name, position + 1, where);
    }
}

static void describe_arity(char *out, size_t size, int lo, int hi);

/*
 * Check a block: every name it uses exists, every label is defined, and its stack balances.
 * The stack is walked from the top of the block, following jumps, always in the same order
 * (so the same problem always gives the same message).
 */
static void check_block(Block *b) {
    char where[300];
    if (b->kind == B_TOP) snprintf(where, sizeof where, "the top level");
    else snprintf(where, sizeof where, "'%s'", b->key->data);
#define FAIL(fmt, ...) fail_at(false, fmt " in %s", __VA_ARGS__, where)

    int *heights = xmalloc((size_t)(b->nraw + 1) * sizeof(int));
    int *opens = xmalloc((size_t)(b->nraw + 1) * sizeof(int));
    int *floor_at = xmalloc((size_t)(b->nraw + 1) * sizeof(int));
    for (int i = 0; i < b->nraw; i++) heights[i] = -1;
    int nwork = 1, capwork = 16;
    Work *work = xmalloc((size_t)capwork * sizeof(Work));
    work[0] = (Work){0, 0, 0, -1};
    int nfloors = 0, capfloors = 16;
    Floor *floors = xmalloc((size_t)capfloors * sizeof(Floor));
    int max = 0;

    while (nwork) {
        Work item = work[--nwork];
        int position = item.position, height = item.height, tries = item.tries, floor = item.floor;
        while (position < b->nraw) {
            RawInstr *r = &b->raw[position];
            if (heights[position] >= 0) {
                if (heights[position] != height) {
                    /* The instruction as its first four words, one space apart */
                    Words w;
                    split_words(r->text, &w);
                    Buf what = {0};
                    for (int i = 0; i < w.n && i < 4; i++) {
                        if (i) buf_addc(&what, ' ');
                        buf_adds(&what, w.w[i]);
                    }
                    FAIL("The stack is %d deep at %s (instruction %d), but %d on another path", height, what.data, position, heights[position]);
                }
                /* A try's handler is the VM's, not a value on the stack, so where it is open
                   must be the same on every path, as the depth must */
                if (opens[position] != tries) {
                    FAIL("%d try handlers are open at instruction %d, but %d on another path", tries, position, opens[position]);
                }
                if (!same_floors(floors, floor_at[position], floor)) {
                    FAIL("The try handlers open at instruction %d were opened at other stack heights on another path", position);
                }
                break;
            }
            heights[position] = height;
            opens[position] = tries;
            floor_at[position] = floor;
            const InstrInfo *info = &INFO[r->op];

            for (int i = 0; i < info->nargs; i++) {
                Str *name = r->names[i];
                int n = r->ints[i];
                switch (info->kinds[i]) {
                case K_LABEL:
                    if (find_label(b, name) < 0) FAIL("Undefined label '%s'", name->data);
                    break;
                case K_FUNCTION:
                    if (!find_function(name)) FAIL("Undefined function '%s'", name->data);
                    break;
                case K_CALLABLE:
                    if (!find_function(name) && builtin_find(name->data, name->len) < 0) FAIL("Undefined function '%s'", name->data);
                    break;
                case K_BUILTIN:
                    if (builtin_find(name->data, name->len) < 0) FAIL("Undefined builtin '%s'", name->data);
                    break;
                case K_KIND:
                    /* An interface is a value too, but nothing else can be done with one */
                    if (!(r->op == OP_PUSH_KIND ? find_kind_or_interface(name) : find_kind(name))) FAIL("Undefined kind '%s'", name->data);
                    break;
                case K_LAMBDA: {
                    Lambda *found = find_lambda(n);
                    if (!found) FAIL("Undefined lambda %d", n);
                    Block *lambda = found->block;
                    /* Its capture lines name slots of the block making it, which MAKE_CLOSURE
                       copies from, so they must be slots this block has */
                    for (int i = 0; i < lambda->nmap; i++) {
                        int outer = lambda->map[i].outer;
                        bool from_closure = lambda->map[i].from_closure;
                        int has = from_closure ? b->ncaptures : b->nlocals;
                        if (outer >= has) {
                            FAIL("Lambda %d captures %s %d, but the block making it has only %d", n,
                                 from_closure ? "captured variable" : "local", outer, has);
                        }
                    }
                    break;
                }
                case K_SLOT:
                    if (n >= b->nlocals) FAIL("Slot %d is not one of the block's %d locals", n, b->nlocals);
                    break;
                case K_GLOBAL:
                    if (n >= prog->nglobals) FAIL("Global slot %d is not one of the program's %d globals", n, prog->nglobals);
                    break;
                case K_STATIC:
                    if (n >= prog->nstatics) FAIL("Static slot %d is not one of the program's %d static fields", n, prog->nstatics);
                    break;
                case K_CAPTURE:
                    if (n >= b->ncaptures) FAIL("Capture %d is not one of the block's %d captured variables", n, b->ncaptures);
                    break;
                case K_TYPE: {
                    char in_where[320];
                    snprintf(in_where, sizeof in_where, "in %s", where);
                    check_type_text(name, in_where);
                    break;
                }
                }
            }
            /* A builtin reads its arguments by position and trusts the count, which the compiler
               checks against the same table, so a count outside its arity is refused here */
            if (r->op == OP_CALL_BUILTIN) {
                const BuiltinInfo *builtin = &builtin_info[builtin_find(r->names[0]->data, r->names[0]->len)];
                if (r->ints[1] < builtin->lo || r->ints[1] > builtin->hi) {
                    char takes[64];
                    describe_arity(takes, sizeof takes, builtin->lo, builtin->hi);
                    FAIL("CALL_BUILTIN passes %s %d argument%s, but it takes %s", builtin->name, r->ints[1], r->ints[1] == 1 ? "" : "s", takes);
                }
            }
            /* An enum's cases are its only objects, made before the program runs, and stay what
               they are: nothing constructs one, and nothing stores into a case's slot */
            if ((r->op == OP_NEW || r->op == OP_CALL_CONSTRUCTOR) && kind_block(r->names[0])->is_enum) {
                FAIL("%s makes an object of enum %s, whose cases are its only objects", info->name, r->names[0]->data);
            }
            /* A constructor whose line says local reaches only its kind's namespace */
            if (r->op == OP_NEW || r->op == OP_CALL_CONSTRUCTOR) {
                Block *k = kind_block(r->names[0]);
                if (k->constructor_local && k->ns != b->ns) {
                    FAIL("%s makes an object of %s, whose constructor is not pub, so only namespace %s can construct it", info->name, r->names[0]->data, k->ns->data);
                }
            }
            if ((r->op == OP_STORE_STATIC || r->op == OP_SET_PATH_STATIC || r->op == OP_DELETE_PATH_STATIC) && case_slot[r->ints[r->op == OP_STORE_STATIC ? 0 : 1]]) {
                FAIL("%s changes %s, a case of an enum, which never changes", info->name, prog->statics[r->ints[r->op == OP_STORE_STATIC ? 0 : 1]]->data);
            }
            /* The block it calls, which a kind's method table lists but a call to a parent's
               method names outright: there must be one, or the call has nothing to run */
            if (r->op == OP_CALL_PARENT && !find_function(method_key(r->names[0], r->names[1]))) {
                FAIL("CALL_PARENT names %s.%s, which has no block", r->names[0]->data, r->names[1]->data);
            }
            if (b->objectless && (r->op == OP_LOAD_FIELD || r->op == OP_SET_FIELD || r->op == OP_CALL_PARENT ||
                                  r->op == OP_BIND_PARENT || r->op == OP_CALL_CONSTRUCTOR)) {
                FAIL("%s can run without an object", info->name);
            }

            /* Wide, since a file can give a count as large as an int holds */
            int64_t pops = info->pops;
            switch (pops) {
            case POPS_PATH: pops = r->path->nkeys + 1; break;
            case POPS_KEYS: pops = r->path->nkeys; break;
            case POPS_COUNT:
            case POPS_COUNT1:
            case POPS_COUNT2:
            case POPS_COUNT3: {
                int at = 0;
                while (info->kinds[at] != K_COUNT) at++;
                pops = (int64_t)r->ints[at] + (POPS_COUNT - info->pops);
                break;
            }
            }
            if (height < pops) {
                FAIL("%s needs %lld value%s but the stack is %d deep at instruction %d", info->name, (long long)pops, pops == 1 ? "" : "s", height, position);
            }
            if (floor >= 0 && height - pops < floors[floor].height) {
                FAIL("%s at instruction %d takes the stack below %d, where the try around it was opened", info->name, position, floors[floor].height);
            }
            /* The loader puts one at the end of the top level itself; anywhere else it would
               end a call's run, leaving its caller in C without a value or its frames */
            if (r->op == OP_HALT && b->kind != B_TOP) {
                FAIL("%s", "HALT ends the program, so it belongs to the top level");
            }
            if (r->op == OP_END_TRY && tries == 0) {
                FAIL("END_TRY at instruction %d closes a try that no TRY opened", position);
            }
            if (r->op == OP_UNSET_ARG) check_unset_arg(b, position, height, where);
            height += info->pushes - (int)pops;
            if (height > max) max = height;

            /* A jump reaches its label with the stack as it is here; JNN keeps the value it
               tested, and a handler starts one deeper, holding the error */
            int target = -1, target_height = height, target_tries = tries, target_floor = floor;
            if (r->op == OP_JMP || r->op == OP_JZ || r->op == OP_JNN || r->op == OP_TRY) {
                target = find_label(b, r->names[0]);
                if (r->op == OP_JNN || r->op == OP_TRY) target_height = height + 1;
            } else if (r->op == OP_CATCH_MATCH || r->op == OP_PASSED) {
                /* CATCH_MATCH: its kind didn't match, so the next catch is tried with the error
                   still on top. PASSED: the slot was passed, so its default is skipped. */
                target = find_label(b, r->names[1]);
            } else if (r->op == OP_FOREACH_NEXT || r->op == OP_FOREACH_NEXT_KEY) {
                /* At the end it jumps without pushing anything */
                target = find_label(b, r->names[2]);
                target_height = height - info->pushes;
            }
            /* A try's handler is open from TRY until END_TRY, or until its catch runs, which
               starts with the floors around the TRY */
            if (r->op == OP_TRY) {
                tries++;
                if (nfloors == capfloors) floors = xrealloc(floors, (size_t)(capfloors *= 2) * sizeof(Floor));
                floors[nfloors] = (Floor){height, floor};
                floor = nfloors++;
            }
            if (r->op == OP_END_TRY) {
                tries--;
                floor = floors[floor].outer;
            }
            if (target >= 0) {
                if (target_height > max) max = target_height;
                if (nwork == capwork) work = xrealloc(work, (size_t)(capwork *= 2) * sizeof(Work));
                work[nwork++] = (Work){target, target_height, target_tries, target_floor};
            }
            if (r->op == OP_JMP || r->op == OP_RET || r->op == OP_RETHROW || r->op == OP_THROW || r->op == OP_HALT) break;
            position++;
        }
        /* Only the top level may end by running out of instructions, which ends the program */
        if (position >= b->nraw && b->kind != B_TOP) {
            FAIL("%s", "The code runs off the end of the block, which must end in RET");
        }
    }
    b->max_stack = max;
    free(heights);
    free(opens);
    free(floor_at);
    free(floors);
    free(work);
#undef FAIL
}

/* ---- Linking --------------------------------------------------------------------------- */

/* A kind's interfaces: its parent's, then the ones it claims itself that the parent's don't
   already include, worked out once so is_a and a type check need only read the list */
static void flatten_interfaces(Kind *c, bool *flattened) {
    if (flattened[c - prog->kinds]) return;
    flattened[c - prog->kinds] = true;
    int n = 0;
    if (c->parent) {
        flatten_interfaces(c->parent, flattened);
        n = c->parent->ninterfaces;
    }
    c->interfaces = xmalloc((size_t)(n + c->block->nimplements) * sizeof(Kind *) + 1);
    if (n) memcpy(c->interfaces, c->parent->interfaces, (size_t)n * sizeof(Kind *));
    for (int i = 0; i < c->block->nimplements; i++) {
        Kind *interface = find_interface(c->block->implements[i]);
        bool known = false;
        for (int j = 0; j < n && !known; j++) known = c->interfaces[j] == interface;
        if (!known) c->interfaces[n++] = interface;
    }
    c->ninterfaces = n;
}

/* "1 argument", "0 to 2 arguments": how many a method takes, for a message */
static void describe_arity(char *out, size_t size, int lo, int hi) {
    if (lo != hi) snprintf(out, size, "%d to %d arguments", lo, hi);
    else snprintf(out, size, "%d argument%s", lo, lo == 1 ? "" : "s");
}

/* A kind objects are made of has every method its interfaces name: pub, and accepting every
   argument count the interface's does. An abstract kind may leave them to its children. */
static void check_implementer(Kind *c) {
    if (c->abstract) return;
    for (int i = 0; i < c->ninterfaces; i++) {
        Block *interface = c->interfaces[i]->block;
        for (int s = 0; s < interface->nsigs; s++) {
            Function *f = NULL;
            for (int m = 0; m < c->nmethods && !f; m++) {
                if (c->methods[m] == interface->sig_names[s] && c->method_vis[m] == V_PUB) f = c->entries[m].function;
            }
            const char *kind = c->name->data, *name = interface->name->data, *method = interface->sig_names[s]->data;
            if (!f) fail_at(false, "Kind %s implements %s but has no pub method %s", kind, name, method);
            if (f->lo > interface->sig_lo[s] || f->hi < interface->sig_hi[s]) {
                char takes[40], asks[40];
                describe_arity(takes, sizeof takes, f->lo, f->hi);
                describe_arity(asks, sizeof asks, interface->sig_lo[s], interface->sig_hi[s]);
                fail_at(false, "Method %s of kind %s takes %s, but %s.%s must accept %s", method, kind, takes, name, method, asks);
            }
        }
    }
}

/* What a constructor's reach forbids: extending a kind whose constructor is local from another
   namespace, since the child would make what the parent's namespace alone may make; and a child
   whose record drops or adds local on a constructor it takes from its parent, so a kind is
   checked against its parent alone */
/* The kind that defines the constructor a kind's record lists, or NULL for none */
static Str *constructor_definer(Block *b) {
    for (int m = 0; m < b->nmethods; m++) {
        if (!strcmp(b->method_names[m]->data, "_")) return b->method_definers[m];
    }
    return NULL;
}

static void check_constructor_reach(Kind *c) {
    Kind *parent = c->parent;
    if (!parent) return;
    const char *kind = c->name->data;
    if (parent->constructor_local && parent->block->ns != c->block->ns) {
        fail_at(false, "Kind %s extends %s, whose constructor is not pub, so only namespace %s can extend it", kind, parent->name->data, parent->block->ns->data);
    }
    Str *mine = constructor_definer(c->block), *theirs = constructor_definer(parent->block);
    if (mine && mine == theirs && c->constructor_local != parent->constructor_local) {
        fail_at(false, "Kind %s takes %s's constructor but %s its local", kind, parent->name->data, c->constructor_local ? "adds" : "drops");
    }
}

/* What final forbids: a child of a final kind, and a child whose entry of a final method's name
   runs another version or no longer says final (or a grandchild could then override it). A
   private entry of that name is the child's own, not an override, so it is left alone. */
static void check_final(Kind *c) {
    Kind *parent = c->parent;
    if (!parent) return;
    const char *kind = c->name->data;
    if (parent->block->is_final) fail_at(false, "Kind %s extends final kind %s", kind, parent->name->data);
    Block *pb = parent->block, *b = c->block;
    /* Every final entry of the parent must be in the child, unchanged: checking each kind against
       its parent then holds for every generation, since a child can't drop one for a grandchild
       to fill */
    for (int p = 0; p < pb->nmethods; p++) {
        if (!pb->method_final[p]) continue;
        const char *method = pb->method_names[p]->data, *definer = pb->method_definers[p]->data;
        bool kept = false;
        for (int m = 0; m < b->nmethods; m++) {
            if (b->method_names[m] != pb->method_names[p] || b->method_vis[m] == V_OWN) continue;
            if (b->method_definers[m] != pb->method_definers[p]) fail_at(false, "Kind %s overrides final method %s of %s", kind, method, definer);
            if (!b->method_final[m]) fail_at(false, "Kind %s inherits final method %s of %s without saying final", kind, method, definer);
            kept = true;
        }
        if (!kept) fail_at(false, "Kind %s leaves out final method %s of %s", kind, method, definer);
    }
}

/* What readonly keeps: a read-only kind's parent and children are read-only too, so its header
   speaks for every field an object of it has, and a child's record of a parent's field says
   readonly exactly where the parent's does, so a kind is checked against its parent alone and no
   generation can drop the word for the next to write through. */
static void check_readonly(Kind *c) {
    Kind *parent = c->parent;
    if (!parent) return;
    const char *kind = c->name->data, *parent_name = parent->name->data;
    Block *pb = parent->block, *b = c->block;
    if (b->is_readonly && !pb->is_readonly) fail_at(false, "Kind %s is read-only but extends %s, which isn't", kind, parent_name);
    if (pb->is_readonly && !b->is_readonly) fail_at(false, "Kind %s extends read-only kind %s without being read-only", kind, parent_name);
    for (int p = 0; p < pb->nfields; p++) {
        for (int f = 0; f < b->nfields; f++) {
            if (b->field_names[f] != pb->field_names[p] || b->field_readonly[f] == pb->field_readonly[p]) continue;
            const char *field = pb->field_names[p]->data;
            if (pb->field_readonly[p]) fail_at(false, "Kind %s inherits read-only field %s of %s without saying readonly", kind, field, parent_name);
            fail_at(false, "Kind %s says field %s of %s is readonly, which %s doesn't", kind, field, parent_name, parent_name);
        }
    }
}

/*
 * A with line: only a read-only kind's, one name for each parameter of its constructor, each a
 * field the constructor's kind can see or the parameter's own name, with its $, which with
 * refuses. A copy is still made by the constructor, which checks what it is given, so a line
 * naming the wrong field makes a wrong copy but never writes a closed field.
 */
static void build_with(Kind *c) {
    Block *b = c->block;
    const char *name = c->name->data;
    if (!b->is_readonly) fail_at(false, "Kind %s has a with line but isn't read-only: with copies a read-only object", name);
    if (b->nwith != c->hi) {
        fail_at(false, "Kind %s's with line names %d parameter%s, but its constructor takes %d", name, b->nwith, b->nwith == 1 ? "" : "s", c->hi);
    }
    Kind *constructor_kind = c;
    for (int m = 0; m < c->nmethods; m++) {
        if (c->methods[m]->len == 1 && c->methods[m]->data[0] == '_') constructor_kind = c->definers[m];
    }
    c->with_fields = xmalloc((size_t)b->nwith * sizeof(int) + 1);
    for (int i = 0; i < b->nwith; i++) {
        Str *field = b->with_names[i];
        if (field->data[0] == '$') {
            c->with_fields[i] = -1;
            continue;
        }
        c->with_fields[i] = kind_field(c, field, constructor_kind);
        if (c->with_fields[i] < 0) fail_at(false, "Kind %s's with line names %s, which isn't a field of it", name, field->data);
        /* A name given twice would make the earlier parameter one no copy could name */
        for (int j = 0; j < i; j++) {
            if (b->with_names[j] == field) fail_at(false, "Kind %s's with line names %s twice", name, field->data);
        }
    }
}

/* An enum's record: what keeps its cases its only objects, and each one's value where it is put.
   A backed enum has one field, value, pub and typed with what its cases are, so every write into
   it goes through check_field_type(), which refuses a case; an enum without values has none. Its
   methods are its own, since it has no parent, and it has no constructor: nothing makes one. */
static void check_enum(Kind *c) {
    Block *b = c->block;
    const char *name = c->name->data;
    if (b->backing) {
        Str *value = str_intern("value", 5);
        if (b->nfields != 1 || b->field_names[0] != value || c->field_declarers[0] != c || b->field_vis[0] != V_PUB
            || b->field_type_texts[0] != b->backing) {
            fail_at(false, "Enum %s must have one field, 'field value %s pub %s', where each case keeps its value", name, name, b->backing->data);
        }
    } else if (b->nfields) {
        fail_at(false, "Enum %s has no values, so it has no fields", name);
    }
    for (int m = 0; m < c->nmethods; m++) {
        const char *method = c->methods[m]->data;
        if (c->definers[m] != c || c->method_declarers[m] != c) {
            fail_at(false, "Method %s of enum %s is another kind's, but an enum's methods are its own", method, name);
        }
        if (!strcmp(method, "_")) fail_at(false, "Enum %s has a constructor, but nothing constructs one", name);
    }
}

static void build_kinds(void) {
    int n = 0;
    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        b->owner = b->owner_name ? find_kind(b->owner_name) : NULL;
        /* A kind block is the initialiser, which sets every slot of the object it builds */
        if (b->kind == B_KIND) b->owner = KIND_INITIALISER;
    }
    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        if (b->kind != B_KIND) continue;
        Kind *c = &prog->kinds[n++];
        c->name = b->name;
        c->abstract = b->is_abstract;
        c->is_enum = b->is_enum;
        c->constructor_local = b->constructor_local;
        c->block = b;
        c->nfields = b->nfields;
        c->fields = b->field_names;
        c->field_vis = b->field_vis;
    }
    for (int i = 0; i < prog->nkinds; i++) {
        Kind *c = &prog->kinds[i];
        Block *b = c->block;
        c->parent = b->parent ? find_kind(b->parent) : NULL;
        c->field_declarers = xmalloc((size_t)b->nfields * sizeof(Kind *) + 1);
        for (int f = 0; f < b->nfields; f++) c->field_declarers[f] = find_kind(b->field_declarers[f]);
        /* Left NULL for a kind with no typed field, so a write to one costs a test of the pointer */
        for (int f = 0; f < b->nfields; f++) {
            if (!b->field_type_texts[f]) continue;
            if (!c->field_types) c->field_types = xcalloc((size_t)b->nfields + 1, sizeof(TypeSpec *));
            c->field_types[f] = read_type(b->field_type_texts[f]);
        }
        /* The same for read-only fields: every field of a read-only kind, and each whose line says so */
        for (int f = 0; f < b->nfields; f++) {
            if (!b->is_readonly && !b->field_readonly[f]) continue;
            if (!c->field_readonly) c->field_readonly = xcalloc((size_t)b->nfields + 1, sizeof(bool));
            c->field_readonly[f] = true;
        }
        /* A typed static field: its slot is the one the statics line names after this kind */
        for (int s = 0; s < b->nstatic_types; s++) {
            Buf full = {0};
            buf_add_str(&full, c->name);
            buf_adds(&full, "::");
            buf_add_str(&full, b->static_names[s]);
            Str *key = str_intern(full.data, full.len);
            free(full.data);
            int slot = -1;
            for (int i = 0; i < prog->nstatics; i++) {
                if (prog->statics[i] == key) slot = i;
            }
            if (slot < 0) fail_at(false, "Static field %s has no slot in the statics line", key->data);
            if (!prog->static_types) prog->static_types = xcalloc((size_t)prog->nstatics + 1, sizeof(TypeSpec *));
            prog->static_types[slot] = read_type(b->static_type_texts[s]);
        }
        c->nmethods = b->nmethods;
        c->methods = b->method_names;
        c->method_vis = b->method_vis;
        c->method_declarers = xmalloc((size_t)b->nmethods * sizeof(Kind *) + 1);
        for (int m = 0; m < b->nmethods; m++) c->method_declarers[m] = find_kind(b->method_declarers[m]);
        c->definers = xmalloc((size_t)b->nmethods * sizeof(Kind *) + 1);
        c->entries = xcalloc((size_t)b->nmethods + 1, sizeof(Entry));
        for (int m = 0; m < b->nmethods; m++) {
            c->definers[m] = find_kind(b->method_definers[m]);
            Str *key = method_key(b->method_definers[m], b->method_names[m]);
            c->entries[m] = (Entry){b->method_names[m], key, find_function(key)};
            if (b->method_names[m]->len == 1 && b->method_names[m]->data[0] == '_') {
                c->lo = c->entries[m].function->lo;
                c->hi = c->entries[m].function->hi;
            }
        }
        if (!strcmp(c->name->data, "Error")) {
            /* The VM fills these in for an error the program didn't throw itself (caught() in
               vm.c), so a kind named Error that lacks one would be written outside its fields */
            static const char *const needed[] = {"message", "file", "line", "trace"};
            for (size_t f = 0; f < sizeof needed / sizeof *needed; f++) {
                if (kind_field(c, str_intern(needed[f], strlen(needed[f])), NULL) < 0) {
                    fail_at(false, "kind Error must declare pub %s, which a caught error is given", needed[f]);
                }
            }
            prog->error_kind = c;
        }
        if (!strcmp(c->name->data, "Html")) prog->html_kind = c;
        if (b->has_with) build_with(c);
    }
    for (int i = 0; i < prog->ninterfaces; i++) {
        Kind *c = &prog->interfaces[i];
        c->interface = c->abstract = true;
    }
    for (int i = 0; i < prog->nblocks; i++) {
        if (prog->blocks[i]->kind == B_INTERFACE) prog->interfaces[prog->blocks[i]->index].block = prog->blocks[i];
    }
    /* Everything that walks a kind's parents (is_a, a catch, a type) would never end on a cycle */
    for (int i = 0; i < prog->nkinds; i++) {
        Kind *c = &prog->kinds[i];
        Kind *k = c->parent;
        for (int steps = 0; k && steps < prog->nkinds; steps++, k = k->parent) {
            if (k == c) fail_at(false, "Kind %s extends itself, through its parents", c->name->data);
        }
    }
    for (int i = 0; i < prog->nkinds; i++) {
        Kind *c = &prog->kinds[i];
        if (c->parent && c->parent->is_enum) fail_at(false, "Kind %s extends enum %s, whose cases are its only objects", c->name->data, c->parent->name->data);
        if (c->is_enum) check_enum(c);
    }
    for (int i = 0; i < prog->nkinds; i++) check_final(&prog->kinds[i]);
    for (int i = 0; i < prog->nkinds; i++) check_constructor_reach(&prog->kinds[i]);
    for (int i = 0; i < prog->nkinds; i++) check_readonly(&prog->kinds[i]);
    bool *flattened = xcalloc((size_t)prog->nkinds + 1, sizeof(bool));
    for (int i = 0; i < prog->nkinds; i++) flatten_interfaces(&prog->kinds[i], flattened);
    free(flattened);
    for (int i = 0; i < prog->nkinds; i++) check_implementer(&prog->kinds[i]);
}

/* The operators quick_binary() in vm.c can do; the comparisons among them give a bool */
static bool quick_operator(int op) {
    switch (op) {
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_MOD:
    case OP_EQUALS: case OP_NOT_EQUALS: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
        return true;
    }
    return false;
}
static bool comparison(int op) {
    return op == OP_EQUALS || op == OP_NOT_EQUALS || op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE;
}

/*
 * Superinstructions: where a sequence the VM runs often starts, its first instruction becomes
 * one that does the whole sequence in one dispatch. The sequence's instructions stay where they
 * are, as orig says they were, and the superinstruction reads its operands from them. So a jump
 * into the middle of a sequence runs the rest of it as before, and one sequence can start
 * inside another. A superinstruction takes its quick path only when nothing in the sequence
 * can fail or run program code; otherwise it runs its first instruction as that alone, and the
 * rest follow one at a time, so errors and their locations are exactly those of the sequence.
 */
static void fuse(Instr *in, Instr *end) {
    for (; in + 1 < end; in++) {
        Instr *next = in + 1, *third = in + 2 < end ? in + 2 : NULL;
        switch (in->orig) {
        case OP_NOT:
            if (next->orig == OP_JZ) in->op = OP_NOT_JZ;
            break;
        case OP_SET_FIELD:
            if (next->orig == OP_POP) in->op = OP_SET_FIELD_POP;
            break;
        case OP_LOAD:
            if (!third) break;
            if (next->orig == OP_PUSH && quick_operator(third->orig)) {
                in->op = comparison(third->orig) && in + 3 < end && in[3].orig == OP_JZ ? OP_LOAD_PUSH_OP_JZ : OP_LOAD_PUSH_OP;
            } else if (next->orig == OP_LOAD && quick_operator(third->orig)) {
                in->op = OP_LOAD_LOAD_OP;
            } else if (next->orig == OP_LOAD_STATIC && quick_operator(third->orig)) {
                in->op = OP_LOAD_STATIC_OP;
            } else if (next->orig == OP_LOAD && third->orig == OP_INDEX_GET) {
                in->op = OP_LOAD_LOAD_INDEX;
            } else if ((next->orig == OP_INC || next->orig == OP_DEC) && third->orig == OP_STORE && third->a == in->a) {
                in->op = OP_STEP_LOCAL;
            }
            break;
        }
    }
}

/* The fewest comparisons a match table is built for: measured, a table of two already ties a
   hit on the first arm and beats everything else */
#define MATCH_TABLE_MIN 2

/*
 * One of a match's comparisons on slot x, as the compiler writes it: LOAD x; the arm's value;
 * EQUALS; NOT; JZ, the JZ jumping to the arm when they are equal. The value is a PUSH of null,
 * a bool, an int or a string, a PUSH_KIND, or a PUSH of an int then NEG, which is how a
 * negative literal is written (the smallest int's NEG overflows, so it isn't one). The
 * comparison's length, 0 when it isn't one, and its key. ponytail: an enum's case
 * (LOAD_STATIC) is no key, being an object made when the run starts; a table built in
 * make_cases() would lift that.
 */
static int match_comparison(const Instr *in, const Instr *end, int32_t slot, Value *key) {
    if (end - in < 5 || in->orig != OP_LOAD || in->a != slot) return 0;
    const Instr *value = &in[1], *rest = &in[2];
    if (value->orig == OP_PUSH_KIND) {
        *key = v_kind(value->p);
    } else if (value->orig == OP_PUSH && match_key_type(value->v.type)) {
        *key = value->v;
        if (rest->orig == OP_NEG && key->type == T_INT && key->i != INT64_MIN && end - rest >= 4) {
            key->i = -key->i;
            rest++;
        }
    } else {
        return 0;
    }
    if (rest[0].orig != OP_EQUALS || rest[1].orig != OP_NOT || rest[2].orig != OP_JZ) return 0;
    return (int)(rest + 3 - in);
}

static void match_insert(MatchTable *t, Value key, int32_t target) {
    for (size_t i = match_hash(key) & t->mask;; i = (i + 1) & t->mask) {
        MatchEntry *e = &t->buckets[i];
        if (match_key_equal(e->key, key)) return;   /* the earlier arm wins, as the comparisons would have it */
        if (e->key.type == T_UNSET) {
            e->key = key;
            e->target = target;
            return;
        }
    }
}

static MatchTable *match_table_new(int count) {
    size_t buckets = 8;
    while (buckets < (size_t)count * 2) buckets *= 2;
    MatchTable *t = xcalloc(1, sizeof(MatchTable) + buckets * sizeof(MatchEntry));
    t->mask = buckets - 1;
    t->shortest = SIZE_MAX;
    return t;
}

/*
 * A match's arms compared one at a time cost a comparison each, so where a block has a run of
 * at least MATCH_TABLE_MIN comparisons of one slot, its first LOAD becomes OP_MATCH_TABLE,
 * which finds the arm by hashing. None of them can fail or run program code for a subject the
 * table answers for, so skipping them changes nothing; the comparisons stay where they are, for
 * any other subject and for a jump into the middle, as a superinstruction's sequence does. The
 * table borrows its strings from the PUSHes, which live as long as the code. Run after fuse(),
 * whose choice for the first LOAD is kept as the table's fallback.
 */
static void match_tables(Instr *in, Instr *end) {
    while (in < end) {
        int32_t slot = in->a;
        Value key;
        int count = 0, length;
        Instr *after = in;
        while ((length = match_comparison(after, end, slot, &key)) > 0) {
            count++;
            after += length;
        }
        if (count < MATCH_TABLE_MIN) {
            in = after == in ? in + 1 : after;
            continue;
        }
        MatchTable *t = match_table_new(count);
        t->miss = (int32_t)(after - prog->code);
        t->fallback = in->op;
        for (Instr *c = in; c < after; c += length) {
            length = match_comparison(c, end, slot, &key);
            match_insert(t, key, c[length - 1].a);
            if (key.type == T_STRING && key.s->len < t->shortest) t->shortest = key.s->len;
            if (key.type == T_STRING && key.s->len > t->longest) t->longest = key.s->len;
        }
        in->op = OP_MATCH_TABLE;
        in->p = t;
        in = after;
    }
}

static void link_program(void) {
    int total = 0;
    for (int i = 0; i < prog->nblocks; i++) total += prog->blocks[i]->nraw + 1;
    prog->code = xcalloc((size_t)total, sizeof(Instr));
    int *positions = NULL;
    /* A builtin is reached only by its name, in a CALL_BUILTIN or a PUSH_FN, so a program that
       names neither with db_open can't open a database */
    int db_open = builtin_find("db_open", strlen("db_open"));

    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        b->entry = prog->ncode;
        int frame = b->nlocals + b->max_stack;
        if (b->kind == B_KIND || b->kind == B_TOP) frame += 0;
        if (frame > prog->max_frame) prog->max_frame = frame;

        /* STORE x; LOAD x; POP, an assignment used as a statement, is STORE x: the LOAD and
           POP are marked dropped. A LABEL between them would be a jump into the middle, so it
           stops the match. */
        bool *dropped = xcalloc((size_t)b->nraw + 1, sizeof(bool));
        for (int j = 0; j + 2 < b->nraw; j++) {
            RawInstr *r = b->raw;
            if ((r[j].op == OP_STORE || r[j].op == OP_STORE_GLOBAL) && r[j + 1].op == (r[j].op == OP_STORE ? OP_LOAD : OP_LOAD_GLOBAL)
                && r[j + 1].ints[0] == r[j].ints[0] && r[j + 2].op == OP_POP) {
                dropped[j + 1] = dropped[j + 2] = true;
            }
        }

        /* Where each raw instruction lands, labels and dropped ones being no instruction */
        positions = xrealloc(positions, (size_t)(b->nraw + 1) * sizeof(int));
        int at = prog->ncode;
        for (int j = 0; j < b->nraw; j++) {
            positions[j] = at;
            if (b->raw[j].op != OP_LABEL && !dropped[j]) at++;
        }
        for (int j = 0; j < b->nraw; j++) {
            RawInstr *r = &b->raw[j];
            if (r->op == OP_LABEL || dropped[j]) continue;
            Instr *in = &prog->code[prog->ncode++];
            in->op = in->orig = (uint8_t)r->op;
            in->file = r->file;
            in->line = r->line;
            in->a = r->ints[0];
            in->b = r->ints[1];
            int label;
            switch (r->op) {
            case OP_PUSH:
                in->v = r->value;
                break;
            case OP_JMP: case OP_JZ: case OP_JNN: case OP_TRY:
                label = find_label(b, r->names[0]);
                in->a = label < 0 ? -1 : positions[label];
                break;
            case OP_CATCH_MATCH:
                in->p = find_kind(r->names[0]);
                label = find_label(b, r->names[1]);
                in->a = label < 0 ? -1 : positions[label];
                break;
            case OP_FOREACH_NEXT: case OP_FOREACH_NEXT_KEY:
                /* a and b are the two slots, so the jump's target is p, an instruction */
                label = find_label(b, r->names[2]);
                in->p = label < 0 ? NULL : prog->code + positions[label];
                break;
            case OP_CALL:
                in->p = find_function(r->names[0]);
                in->a = r->ints[1];
                break;
            case OP_CALL_BUILTIN:
                in->a = builtin_find(r->names[0]->data, r->names[0]->len);
                in->b = r->ints[1];
                if (in->a == db_open) prog->opens_databases = true;
                break;
            case OP_CHECK_PARAM:
                in->p = read_type(r->names[1]);
                break;
            case OP_CHECK_RETURN:
                in->p = read_type(r->names[0]);
                break;
            case OP_PUSH_FN: {
                Function *f = find_function(r->names[0]);
                int builtin = builtin_find(r->names[0]->data, r->names[0]->len);
                if (f) in->v = v_func(f->value);
                else if (builtin >= 0) in->v = v_func(builtin_value(builtin));
                if (!f && builtin == db_open) prog->opens_databases = true;
                break;
            }
            case OP_MAKE_CLOSURE:
                in->p = find_lambda(r->ints[0]);
                break;
            case OP_PUSH_KIND:
                in->p = find_kind_or_interface(r->names[0]);
                break;
            case OP_CALL_CONSTRUCTOR:
                in->p = find_kind(r->names[0]);
                break;
            case OP_NEW:
                in->p = find_kind(r->names[0]);
                in->a = r->ints[1];
                break;
            case OP_CALL_PARENT:
                in->p = find_function(method_key(r->names[0], r->names[1]));
                in->a = r->ints[2];
                break;
            case OP_BIND_PARENT:
                in->p = find_kind(r->names[0]);
                in->v = v_str(r->names[1]);
                break;
            case OP_LOAD_FIELD: case OP_SET_FIELD: case OP_GET_PROPERTY: case OP_GET_PROPERTY_QUIET:
            case OP_GET_PROPERTY_EXISTING: case OP_GET_METHOD:
                in->p = r->names[0];
                break;
            case OP_CALL_METHOD: case OP_CALL_METHOD_NAMED:
                in->p = r->names[1];
                break;
            case OP_PASSED:
                label = find_label(b, r->names[1]);
                in->b = label < 0 ? -1 : positions[label];
                break;
            case OP_SET_PATH: case OP_SET_PATH_GLOBAL: case OP_SET_PATH_CAPTURED: case OP_SET_PATH_THIS:
            case OP_SET_PATH_STATIC:
            case OP_DELETE_PATH: case OP_DELETE_PATH_GLOBAL: case OP_DELETE_PATH_CAPTURED: case OP_DELETE_PATH_THIS:
            case OP_DELETE_PATH_STATIC:
                in->p = r->path;
                in->a = r->ints[1];
                break;
            }
        }
        if (b->kind == B_TOP) {
            prog->code[prog->ncode].op = prog->code[prog->ncode].orig = OP_HALT;
            prog->ncode++;
        }
        fuse(prog->code + b->entry, prog->code + prog->ncode);
        match_tables(prog->code + b->entry, prog->code + prog->ncode);
        free(dropped);
        free(b->raw);
        free(b->label_names);
        free(b->label_at);
        b->raw = NULL;
    }
    free(positions);
}

/* ---- The file -------------------------------------------------------------------------- */

/* Where reading a file starts: the paths its @ lines resolve against, and its lines, in a copy
   the caller frees (with `lines`) once it is done */
static char *start_reading(const char *text, size_t len, const char *path) {
    have_cwd = getcwd(cwd, sizeof cwd) != NULL;
    last_file = NULL;
    /* Piped bytecode has no path: its errors say "on line N", and its paths are relative to the
       working directory */
    file_path = path ? str_intern(path, strlen(path)) : NULL;
    {
        char *dir = strdup(path ? path : ".");
        char *slash = strrchr(dir, '/');
        if (!slash) strcpy(dir, ".");
        else if (slash == dir) dir[1] = '\0';
        else *slash = '\0';
        /* Interned, since it outlives the load (paths resolve against it while the program runs) */
        Str *absolute = absolute_path(dir);
        base_dir = str_intern(absolute->data, absolute->len);
        decref(v_str(absolute));
        free(dir);
    }
    /* Split into lines in a copy; a NUL in the file ends its line early, which no valid file has */
    char *copy = xmalloc(len + 1);
    memcpy(copy, text, len);
    copy[len] = '\0';
    nlines = 1;
    for (size_t i = 0; i < len; i++) nlines += copy[i] == '\n';
    lines = xmalloc((size_t)nlines * sizeof(char *));
    nlines = 0;
    for (char *p = copy;;) {
        lines[nlines++] = p;
        char *nl = memchr(p, '\n', (size_t)(copy + len - p));
        if (!nl) break;
        *nl = '\0';
        p = nl + 1;
    }
    at_line = 0;
    return copy;
}

/* The whole of a file's reading, which fail() leaves by jumping back to load() */
__attribute__((noinline)) static Program *read_program(char *copy) {
    Words w;
    char *line = next_line();
    split_words(line ? line : "", &w);
    if (w.n != 3 || strcmp(w.w[0], "GAZLANG") || strcmp(w.w[1], "BYTECODE")) fail("Not a bytecode file");
    if (strcmp(w.w[2], "3")) fail("Bytecode version %s, but this is GazLang bytecode 3", w.w[2]);

    prog = xcalloc(1, sizeof(Program));
    line = next_line();
    split_words(line ? line : "", &w);
    if (strcmp(w.w[0], "globals")) fail("Expected 'globals'");
    for (int i = 1; i < w.n; i++) prog->globals = push_name(prog->globals, &prog->nglobals, intern(w.w[i]));

    /* A static field is named "Kind::name", the kind being the one that declares it, so a
       child and its parent name the same slot. The line is optional, as most programs have none */
    line = next_line();
    if (line) {
        split_words(line, &w);
        if (!strcmp(w.w[0], "statics")) {
            for (int i = 1; i < w.n; i++) prog->statics = push_name(prog->statics, &prog->nstatics, intern(w.w[i]));
        } else {
            at_line--;      /* not ours, so the block reader gets this line */
        }
    }

    int cap = 8;
    prog->blocks = xmalloc((size_t)cap * sizeof(Block *));
    while ((line = next_line())) {
        if (prog->nblocks == cap) prog->blocks = xrealloc(prog->blocks, (size_t)(cap *= 2) * sizeof(Block *));
        prog->blocks[prog->nblocks++] = read_block(line);
    }
    if (prog->nblocks == 0 || prog->blocks[0]->kind != B_TOP) fail("Expected a top block");

    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        if (b->kind == B_FN) prog->nfunctions++;
        if (b->kind == B_KIND) prog->nkinds++;
        if (b->kind == B_LAMBDA) prog->nlambdas++;
        if (b->kind == B_INTERFACE) b->index = prog->ninterfaces++;
    }
    prog->interfaces = xcalloc((size_t)prog->ninterfaces + 1, sizeof(Kind));
    prog->functions = xcalloc((size_t)prog->nfunctions + 1, sizeof(Function));
    prog->kinds = xcalloc((size_t)prog->nkinds + 1, sizeof(Kind));
    prog->lambdas = xcalloc((size_t)prog->nlambdas + 1, sizeof(Lambda));
    int nf = 0, nl = 0;
    for (int i = 0; i < prog->nblocks; i++) {
        Block *b = prog->blocks[i];
        if (b->kind == B_FN) {
            Function *f = &prog->functions[nf++];
            f->name = b->name;
            f->lo = b->lo;
            f->hi = b->hi;
            f->block = b;
            f->value = xcalloc(1, sizeof(Func));
            f->value->gc.rc = INT64_MAX / 2;
            f->value->kind = F_NAMED;
            f->value->name = b->name;
            f->value->function = f;
        } else if (b->kind == B_LAMBDA) {
            prog->lambdas[nl++] = (Lambda){b->index, b};
        }
    }
    int nc = prog->nkinds;
    prog->nkinds = 0;
    for (int i = 0; i < prog->nblocks; i++) {
        if (prog->blocks[i]->kind == B_KIND) prog->kinds[prog->nkinds++].name = prog->blocks[i]->name;
        if (prog->blocks[i]->kind == B_INTERFACE) prog->interfaces[prog->blocks[i]->index].name = prog->blocks[i]->name;
    }
    (void)nc;
    case_slot = xcalloc((size_t)prog->nstatics + 1, sizeof(bool));
    for (int i = 0; i < prog->nblocks; i++) {
        if (prog->blocks[i]->kind == B_KIND) check_record(prog->blocks[i]);
        if (prog->blocks[i]->kind == B_INTERFACE) check_interface(prog->blocks[i]);
        if (prog->blocks[i]->is_enum) find_case_slots(prog->blocks[i]);
        Str *owner = prog->blocks[i]->owner_name;
        if (owner && !find_kind(owner)) {
            fail_at(false, "Block %s is written in undefined kind '%s'",
                    prog->blocks[i]->key->data, owner->data);
        }
    }
    mark_objectless();
    /* An interface and an enum are records with no code */
    for (int i = 0; i < prog->nblocks; i++) {
        if (prog->blocks[i]->kind != B_INTERFACE && !prog->blocks[i]->is_enum) check_block(prog->blocks[i]);
    }
    free(case_slot);
    case_slot = NULL;

    build_kinds();
    /* What a catch sees is made as an Error (caught() in vm.c), so a file that can catch needs
       the kind, whatever its own catch clauses name */
    if (!prog->error_kind) {
        for (int i = 0; i < prog->nblocks; i++) {
            for (int j = 0; j < prog->blocks[i]->nraw; j++) {
                int op = prog->blocks[i]->raw[j].op;
                if (op == OP_CATCH_VALUE || op == OP_CATCH_MATCH) {
                    fail_at(false, "%s needs a kind Error, which is what a caught error is made as", INFO[op].name);
                }
            }
        }
    }
    link_program();
    free(lines);
    free(copy);
    return prog;
}

/* Only the jump's landing place, with the reading in a function of its own (noinline, so the
   compiler can't fold it back in): a local that changes after setjmp() has no certain value after
   a longjmp(), and gcc warns of every one it finds in the function that calls setjmp(), those of
   the functions inlined into it included */
Program *load(const char *text, size_t len, const char *path) {
    char *copy = start_reading(text, len, path);
    if (setjmp(failed)) return NULL;
    return read_program(copy);
}

/* The files a program is made of, from its bytecode's @ lines: each once, as the loader shows it,
   without <builtin> and <std>, whose code is built in. What gaz --watch watches. The bytecode is
   the source file at path compiled, so its paths resolve as running that file resolves them. A
   malloc'd list of malloc'd paths, its length in *n; NULL if the bytecode is broken. */
char **source_files(const char *text, size_t len, const char *path, int *n) {
    char *copy = start_reading(text, len, path);
    /* Static, so they are still right after a jump back from a broken line */
    static char **files;
    static int count;
    files = NULL;
    count = 0;
    if (setjmp(failed)) {
        for (int i = 0; i < count; i++) free(files[i]);
        free(files);
        free(lines);
        free(copy);
        return NULL;
    }
    char *line;
    while ((line = next_line())) {
        if (line[0] != '@') continue;
        Words w;
        split_words(line, &w);
        Str *file = NULL;
        int at;
        read_location(&w, &file, &at);
        if (!file || file->data[0] == '<') continue;
        bool seen = false;
        for (int i = 0; i < count && !seen; i++) seen = strcmp(files[i], file->data) == 0;
        if (seen) continue;
        files = xrealloc(files, (size_t)(count + 1) * sizeof(char *));
        files[count++] = strdup(file->data);
    }
    free(lines);
    free(copy);
    *n = count;
    return files;
}

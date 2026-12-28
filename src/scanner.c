// The scanner of the Raku grammar: a lexer written by hand, since what a
// Raku token is depends on the tokens before it. It keeps the kind of the
// last token (so "/" after a term divides and "/" after an operator opens a
// regex) and a stack of what it is inside (a string, a regex, a Pod block,
// code interpolated in one of them), and returns one token a call.
//
// The words and many of the rules come from vim-raku's syntax file
// (LICENSE.vim-raku beside the grammar).
//
// A highlighter may run it over a file nobody has vetted, so nothing here
// trusts its input: the stack and every look ahead are bounded, and each token
// takes at least one character.

#include "tree_sitter/parser.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The kinds of token, in the order of the grammar's externals (test/driver.c's
// `names` mode checks it). They are for the reader of the tree alone: what a
// token is called never changes how the next one is read, which is `Prev`.
enum Token {
  COMMENT,
  POD,
  POD_DIRECTIVE,
  POD_HEADING,
  STRING,
  ESCAPE,
  REGEX,
  REGEX_QUANTIFIER,
  REGEX_ANCHOR,
  CHARACTER_CLASS,
  NUMBER,
  VERSION,
  VARIABLE,
  ATTRIBUTE_VARIABLE,
  PLACEHOLDER_VARIABLE,
  SPECIAL_VARIABLE,
  DYNAMIC_VARIABLE,
  COMPILER_VARIABLE,
  SELF,
  SCOPE_DECLARATOR,
  ROUTINE_DECLARATOR,
  PACKAGE_DECLARATOR,
  IMPORT,
  PRAGMA,
  PHASER,
  TRAIT,
  CONTROL_FLOW,
  STATEMENT_PREFIX,
  WORD_OPERATOR,
  TYPE,
  FUNCTION,
  CALL,
  METHOD,
  NQP_OP,
  CONSTANT,
  PAIR_KEY,
  TRAIT_NAME,
  REGEX_ADVERB,
  LABEL,
  IDENTIFIER,
  OPERATOR,
  META_OPERATOR,
  TERNARY_OPERATOR,
  ARROW,
  STUB,
  PUNCTUATION,
};

// What a scan returns besides a token.
#define AGAIN (-1)   // what it is inside changed: ask the new top of the stack
#define NOTHING (-2) // the end of the file
#define FAT (-3)     // a quoting word turned out to be a pair's key (q => 1)

// The kind of the last token.
enum Prev {
  P_START,       // a statement begins
  P_OP,          // an operator, an opening bracket, a keyword: a term comes next
  P_TERM,        // a variable, a literal, a closing bracket: an operator comes next
  P_WORD,        // a bare name: either
  P_CALL,        // a routine's name with no parentheses: its arguments come next
  P_DOT,         // a method's name comes next
  P_DECL_NAME,   // after sub, method, token: the name it declares
  P_DECL_MULTI,  // after multi, proto, only: a declarator or the name
  P_DECL_TYPE,   // after class, role, grammar: the name it declares
  P_DECL_ENUM,   // after enum
  P_ENUM_NAME,   // after an enum's name: its words come next
  P_DECL_CONST,  // after constant
  P_USE,         // after use, need, no: a module or a pragma
  P_IS,          // after is: a trait or a parent class
  P_CLOSE_BRACE, // after "}": a statement ended if a new line follows
  P_KEY,         // after :name
};

enum Pos { POS_TERM, POS_OP, POS_WORD };

enum Kind { C_CODE, C_STRING, C_REGEX, C_POD };

// A string's flags: what is interpolated in it.
#define S_SCALAR 1
#define S_ARRAY 2
#define S_HASH 4
#define S_FUNCTION 8
#define S_CLOSURE 16
#define S_BACKSLASH 32
#define S_QUOTE_ESCAPES 64 // only a backslash before a backslash or the delimiter
#define S_HEREDOC 128
#define S_QQ (S_SCALAR | S_ARRAY | S_HASH | S_FUNCTION | S_CLOSURE | S_BACKSLASH)
// A string's extra.
#define X_AFTER_VAR 1 // a variable was just read: its subscripts and calls follow
#define X_AFTER_DOT 2 // and its "." too: the method's name is next
#define X_THEN 4      // tr's first half: the second follows it
#define X_ALT 8       // a low quote: either closing quote ends it

// A regex's flags.
#define R_P5 1
#define R_SUBST 2
#define R_QUANT 4  // after "**": a count follows
#define R_ANGLE 8  // after "<": a rule's name follows
#define R_BLOCK 16 // a token's, rule's or regex's own block
#define R_FRESH 32 // nothing of the block has been read

// Code's flags.
#define K_POSTFIX 1 // a subscript after an interpolated variable

// A Pod block's flags.
#define D_DELIMITED 1
#define D_PARAGRAPH 2
#define D_FINISH 4
#define D_HEADING 8 // the rest of the line is a heading
#define D_BOL 16    // at the start of a line

// The scanner's flags.
#define F_STARTED 1       // a token has been read (else: the file's first line)
#define F_REGEX_DECL 2    // after token, rule, regex: the next "{" opens a regex
#define F_AFTER_COMMENT 4 // the last token was a comment: as white space
#define F_HYPER 8         // a hyper operator's first half was read (the >> of >>+<<)

typedef struct {
  int32_t open;  // the bracket that nests (0: none)
  int32_t close; // what ends it
  uint32_t hash; // a heredoc's terminator
  uint16_t depth;
  uint16_t len;
  uint8_t kind;
  uint8_t flags;
  uint8_t count; // how many times the delimiter is written ("[[" is 2)
  uint8_t extra;
} Ctx;

typedef struct {
  uint32_t hash;
  uint16_t len;
  uint8_t flags;
  uint8_t zero;
} Heredoc;

// (Tree-sitter keeps the scanner's state with every token: a deep stack is
// memory a file could be made to take. Real files nest half as deep.)
#define MAX_STACK 12
#define MAX_HEREDOCS 4

typedef struct {
  int32_t last_op;     // the operator character just before, if nothing came between
  uint8_t prev;
  uint8_t flags;
  uint8_t angle_block; // tokens to wait before looking far for a ">" again
  uint8_t heredocs;
  uint8_t depth;
  Heredoc heredoc[MAX_HEREDOCS];
  Ctx stack[MAX_STACK];
} Scanner;

#define LA (l->lookahead)
#define ADV() l->advance(l, false)
#define PASS() l->advance(l, true)
#define END() l->mark_end(l)
#define AT_EOF() l->eof(l)
#define BACKTICK 0x60

// ---------------------------------------------------------------- characters

static bool is_space(int32_t c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == 0x0b || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
         c == 0x205F || c == 0x3000 || c == 0xFEFF;
}

static bool is_hspace(int32_t c) { return c == ' ' || c == '\t'; }

static bool is_digit(int32_t c) { return c >= '0' && c <= '9'; }

static bool is_upper(int32_t c) { return c >= 'A' && c <= 'Z'; }

static bool is_lower(int32_t c) { return c >= 'a' && c <= 'z'; }

// A letter, as far as a name goes. Past ASCII it is every character that
// isn't in one of the blocks of punctuation and symbols (no tables).
static bool is_alpha(int32_t c) {
  if (c < 0x80) return is_lower(c) || is_upper(c) || c == '_';
  if (c < 0xC0) return c == 0xAA || c == 0xB5 || c == 0xBA;
  if (c == 0xD7 || c == 0xF7) return false;
  if (c >= 0x2000 && c <= 0x2BFF) return false;
  if (c >= 0x2E00 && c <= 0x2E7F) return false;
  if (c >= 0x3000 && c <= 0x303F) return false;
  if (c >= 0xFF00 && c <= 0xFF0F) return false;
  if (c >= 0xFF5B && c <= 0xFF65) return false;
  if (c == 0xFEFF || c == 0xFFFD || c > 0x10FFFF) return false;
  return true;
}

static bool is_word(int32_t c) { return is_alpha(c) || is_digit(c); }

static bool is_hex(int32_t c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

static bool is_sigil(int32_t c) { return c == '$' || c == '@' || c == '%' || c == '&'; }

static bool one_of(int32_t c, const char *set) { return c > 0 && c < 0x80 && strchr(set, (int)c) != NULL; }

// The kind of a variable with this twigil: $*x, $?x, $.x, $!x, $^x, $:x.
static int twigil_kind(int32_t c) {
  switch (c) {
    case '*': return DYNAMIC_VARIABLE;
    case '?': return COMPILER_VARIABLE;
    case '.':
    case '!': return ATTRIBUTE_VARIABLE;
    case '^':
    case ':': return PLACEHOLDER_VARIABLE;
    default: return VARIABLE; // $=pod, $~MAIN
  }
}

// The bracket that closes this one (0: not an opening bracket).
static int32_t closer(int32_t c) {
  switch (c) {
    case '(': return ')';
    case '[': return ']';
    case '{': return '}';
    case '<': return '>';
    case 0xAB: return 0xBB;     // « »
    case 0x2018: return 0x2019; // ‘ ’
    case 0x201A: return 0x2019; // ‚ ’
    case 0x201C: return 0x201D; // “ ”
    case 0x201E: return 0x201D; // „ ”
    case 0x2039: return 0x203A; // ‹ ›
    case 0x27E8: return 0x27E9; // ⟨ ⟩
    case 0x27E6: return 0x27E7; // ⟦ ⟧
    case 0x2983: return 0x2984; // ⦃ ⦄
    case 0x300C: return 0x300D; // 「 」
    case 0x300E: return 0x300F; // 『 』
    case 0xFF62: return 0xFF63; // ｢ ｣
    case 0x301D: return 0x301E; // 〝 〞
    default: break;
  }
  // The blocks of brackets where each opening one is followed by its
  // closing one.
  static const int32_t RANGES[][2] = {{0x0F3A, 0x0F3D}, {0x169B, 0x169C}, {0x2045, 0x2046}, {0x207D, 0x207E}, {0x208D, 0x208E}, {0x2329, 0x232A}, {0x2768, 0x2775}, {0x27E6, 0x27EF},
                                      {0x2983, 0x2998}, {0x29D8, 0x29DB}, {0x29FC, 0x29FD}, {0x3008, 0x3011}, {0x3014, 0x301B}, {0xFE59, 0xFE5E},
                                      {0xFF5F, 0xFF60}};
  for (unsigned i = 0; i < sizeof RANGES / sizeof RANGES[0]; i++) {
    if (c >= RANGES[i][0] && c <= RANGES[i][1]) return (c - RANGES[i][0]) % 2 == 0 ? c + 1 : 0;
  }
  return 0;
}

// Whether the word is in a list of words with a space either side of each.
static bool in_list(const char *word, int len, const char *list) {
  if (len <= 0) return false;
  for (const char *p = list; (p = strstr(p, word)) != NULL; p++) {
    if (p > list && p[-1] == ' ' && p[len] == ' ') return true;
  }
  return false;
}

// -------------------------------------------------------------------- state

static Ctx *top(Scanner *s) { return s->depth ? &s->stack[s->depth - 1] : NULL; }

static Ctx *push(Scanner *s, uint8_t kind, int32_t open, int32_t close, uint8_t flags) {
  if (s->depth >= MAX_STACK) return NULL;
  Ctx *c = &s->stack[s->depth++];
  memset(c, 0, sizeof *c);
  c->kind = kind;
  c->open = open;
  c->close = close;
  c->flags = flags;
  c->depth = 1;
  c->count = 1;
  return c;
}

static void pop(Scanner *s) {
  if (!s->depth) return;
  Ctx gone = s->stack[--s->depth];
  Ctx *t = top(s);
  // A subscript or a call after a variable in a string: more may follow.
  if (gone.kind == C_CODE && (gone.flags & K_POSTFIX) && t && t->kind == C_STRING) t->extra |= X_AFTER_VAR;
}

static int emit(Scanner *s, int token, uint8_t prev) {
  s->prev = prev;
  s->last_op = 0;
  return token;
}

// An operator of the kind token, c its character that what follows may join.
static int emit_op_as(Scanner *s, int token, int32_t c, uint8_t prev) {
  s->prev = prev;
  s->last_op = c;
  return token;
}

static int emit_op(Scanner *s, int32_t c, uint8_t prev) { return emit_op_as(s, OPERATOR, c, prev); }

static enum Pos position(const Scanner *s, bool newline) {
  switch (s->prev) {
    case P_TERM:
    case P_KEY: return POS_OP;
    case P_CLOSE_BRACE: return newline ? POS_TERM : POS_OP;
    case P_WORD:
    case P_CALL: return POS_WORD;
    default: return POS_TERM;
  }
}

// Whether ?? or !! would be the ternary's here. (is !!$x: a term is due after
// a call with no parentheses.)
static bool ternary_due(const Scanner *s, enum Pos pos) { return pos != POS_TERM && s->prev != P_CALL; }

// ------------------------------------------------------------------- words

typedef struct {
  char text[48];  // its ASCII (another character is \x01), "::" and all
  int len;
  int segment;    // where its last "::" part begins in text
  int32_t first;
  int32_t after;  // the character right after it
  uint8_t colons; // how many ":" after it were looked past (not a "::" in it)
  bool qualified; // has a "::"
  bool dangling;  // a "-" or "'" after it was looked past
  bool whole;     // all of it is in text
} Word;

static void word_push(Word *w, int32_t c) {
  if (w->len < (int)sizeof w->text - 1) {
    w->text[w->len++] = (c > 0 && c < 0x80) ? (char)c : '\x01';
    w->text[w->len] = 0;
  } else {
    w->whole = false;
  }
}

// Reads a name: letters and digits, "-" and "'" between letters, "::"
// between parts. The token ends at the name's end; what follows is only
// looked at. stop: a character that is never part of it (a string's
// closing delimiter).
static void read_word(TSLexer *l, Word *w, int32_t stop) {
  memset(w, 0, sizeof *w);
  w->whole = true;
  w->first = LA;
  for (;;) {
    while (is_word(LA) && LA != stop && !AT_EOF()) {
      word_push(w, LA);
      ADV();
      END();
    }
    int32_t c = LA;
    if ((c == '-' || c == '\'') && c != stop) {
      ADV();
      if (is_alpha(LA) && LA != stop) {
        word_push(w, c);
        continue;
      }
      w->after = c;
      w->dangling = true;
      return;
    }
    if (c == ':' && c != stop) {
      ADV();
      if (LA == ':') {
        ADV();
        if (is_alpha(LA)) {
          word_push(w, ':');
          word_push(w, ':');
          w->qualified = true;
          w->segment = w->len;
          continue;
        }
        w->after = ':';
        w->colons = 2;
        return;
      }
      w->after = ':';
      w->colons = 1;
      return;
    }
    w->after = c;
    return;
  }
}

static bool word_is(const Word *w, const char *text) { return w->whole && strcmp(w->text, text) == 0; }

static bool word_in(const Word *w, const char *list) { return w->whole && !w->qualified && in_list(w->text, w->len, list); }

// Its last part begins with a capital.
static bool word_capital(const Word *w) { return is_upper((unsigned char)w->text[w->segment]); }

// Its last part is capitals alone (MAX-SIZE).
static bool word_all_caps(const Word *w) {
  int n = 0;
  for (int i = w->segment; i < w->len; i++) {
    char c = w->text[i];
    if (is_lower((unsigned char)c) || c == '\x01') return false;
    if (is_upper((unsigned char)c)) n++;
  }
  return n >= 2;
}

static const char ROUTINE_DECLARATORS[] = " sub method submethod macro ";
static const char MULTI_DECLARATORS[] = " multi proto only ";
static const char REGEX_DECLARATORS[] = " token rule regex ";
static const char TYPE_DECLARATORS[] = " class role grammar module package slang knowhow native subset ";
static const char USE_WORDS[] = " use need no import require ";
static const char SCOPE_WORDS[] = " my our has state temp let anon augment supersede unit ";
static const char FLOW_WORDS[] = " if elsif else unless with orwith without when default given for loop repeat while until whenever ";
static const char STATEMENT_PREFIXES[] = " gather supply react do try start once lazy eager hyper race sink quietly ";
// Routines that steer control: keywords with or without parentheses.
static const char CONTROL_ROUTINES[] =
  " return return-rw die fail warn exit take take-rw make emit done next last redo succeed proceed leave goto callsame callwith nextsame nextwith samewith nextcallee lastcall ";
static const char TRAIT_WORDS[] = " does but of returns handles trusts hides also where will ";
static const char PHASERS[] = " BEGIN CHECK INIT END ENTER LEAVE KEEP UNDO FIRST NEXT LAST PRE POST CATCH CONTROL QUIT CLOSE DOC COMPOSE ";
// Operators spelled as words that are nothing else.
static const char WORD_OPERATORS[] = " and or xor andthen orelse notandthen so not ";
// Operators spelled as words where an operator can stand; names elsewhere.
static const char INFIX_WORDS[] = " x xx div mod gcd lcm eq ne lt le gt ge leg cmp eqv before after min max minmax unicmp coll o ff fff ";
static const char META_WORDS[] =
  " div mod gcd lcm xx x does but cmp leg eq ne gt ge lt le before after eqv min max not so andthen and or orelse unicmp coll minmax ";
static const char CONSTANTS[] = " True False Nil Inf NaN Empty pi tau Less Same More ";
static const char PRAGMAS[] =
  " MONKEY MONKEY-GUTS MONKEY-SEE-NO-EVAL MONKEY-TYPING MONKEY-BARS MONKEY-BRAINS MONKEY-BUSINESS MONKEY-TRAP MONKEY-SHINE MONKEY-WRENCH experimental fatal isms lib newline nqp "
  "precompilation soft strict trace variables worries internals invocant parameters dynamic-scope attributes customs ";
static const char NATIVE_TYPES[] =
  " int int1 int2 int4 int8 int16 int32 int64 uint uint1 uint2 uint4 uint8 uint16 uint32 uint64 num num32 num64 str byte bit atomicint size_t ssize_t long longlong ulong ulonglong "
  "buf buf8 buf16 buf32 buf64 blob blob8 blob16 blob32 blob64 utf8 utf16 utf32 complex64 complex128 ";
static const char CAPITAL_TYPES[] = " IO NFC NFD NFKC NFKD CORE GLOBAL PROCESS MY OUR SETTING OUTER CALLER DYNAMIC UNIT COMPILING ";
static const char CAPITAL_ROUTINES[] = " EVAL EVALFILE ";
static const char OPERATOR_CATEGORIES[] = " infix prefix postfix circumfix postcircumfix term trait_mod trait_auxiliary trait_verb ";
static const char REGEX_SCOPES[] = " my our state temp let constant ";
// Routines called without parentheses often enough to know by name.
static const char ROUTINES[] =
  " say put print printf note dd prompt slurp spurt open close lines words get getc push pop shift unshift append prepend splice elems end keys values kv pairs antipairs map grep first "
  "sort reverse join split comb chars uc lc tc tclc fc flip chomp chop trim trim-leading trim-trailing substr index rindex sprintf abs sqrt floor ceiling round truncate exp log log10 "
  "sin cos tan srand pick roll sum unique squish repeated flat defined item list hash set bag mix sleep run shell chdir mkdir rmdir unlink dir await zip cross ok nok isnt "
  "is-deeply is-approx like unlike cmp-ok isa-ok does-ok can-ok lives-ok dies-ok throws-like fails-like eval-lives-ok eval-dies-ok plan pass flunk skip skip-rest todo diag subtest "
  "done-testing bail-out use-ok signal indir ";

// --------------------------------------------------------------- look ahead

// A heredoc's terminator: its characters, hashed, without the white space
// around them. Reads to the end of the line or to stop, which it leaves.
// One written in delimiters is short: looking far for its end, at each of
// many on a line, is time a file could be made to take.
static Heredoc read_terminator(TSLexer *l, int32_t stop) {
  while (is_hspace(LA)) ADV();
  uint32_t hash = 2166136261u, kept = hash;
  uint32_t n = 0, kept_n = 0;
  while (!AT_EOF() && LA != '\n' && (stop == 0 || (LA != stop && n < 200))) {
    hash = (hash ^ (uint32_t)LA) * 16777619u;
    n++;
    if (!is_space(LA)) {
      kept = hash;
      kept_n = n;
    }
    ADV();
  }
  Heredoc h = {kept, (uint16_t)(kept_n > 0xFFFF ? 0xFFFF : kept_n), 0, 0};
  return h;
}

// Whether a ">" closes the "<" just read, within a few lines. Leaves the
// lexer after it.
static bool find_angle_close(TSLexer *l, bool same_line) {
  int depth = 1, lines = 0, n = 0, most = same_line ? 400 : 4000;
  while (!AT_EOF() && n++ < most) {
    int32_t c = LA;
    if (c == '\n') {
      if (same_line || ++lines > 40) return false;
    } else if (c == '\\') {
      ADV();
      if (AT_EOF()) return false;
    } else if (c == '<') {
      depth++;
    } else if (c == '>') {
      if (--depth == 0) {
        ADV();
        return true;
      }
    }
    ADV();
  }
  return false;
}

// After a "." in a string: whether methods follow, the last of them called
// with parentheses ($x.raku.subst(...)). Only looks.
static bool call_follows(TSLexer *l, int32_t stop) {
  for (int n = 0; n < 200; n++) {
    if (LA == stop || AT_EOF()) return false;
    if (!is_alpha(LA)) return false;
    while (n++ < 200 && LA != stop) {
      if (is_word(LA)) {
        ADV();
      } else if (LA == '-') {
        ADV();
        if (!is_alpha(LA)) return false;
      } else {
        break;
      }
    }
    if (LA == stop) return false;
    if (LA == '(') return true;
    if (LA != '.') return false;
    ADV();
  }
  return false;
}

// Whether what a variable in a string is followed by makes it interpolate:
// a subscript, or a method called with parentheses. Only looks, and at
// nothing that could end the string.
static bool postfix_follows(TSLexer *l, int32_t stop, const char *brackets) {
  if (LA == stop) return false;
  if (one_of(LA, brackets)) return true;
  if (LA != '.') return false;
  ADV();
  return call_follows(l, stop);
}

// ------------------------------------------------------------------ comments

// At "#". A line's comment, or one in brackets after "#" and a backtick,
// "#|" or "#=".
static int scan_comment(Scanner *s, TSLexer *l) {
  ADV();
  bool bracketed = false;
  if (LA == BACKTICK || LA == '|' || LA == '=') {
    ADV();
    bracketed = true;
  }
  int32_t open = LA, close = bracketed ? closer(open) : 0;
  if (close) {
    int count = 0;
    while (LA == open && count < 16 && !AT_EOF()) {
      ADV();
      count++;
    }
    int depth = 1;
    while (!AT_EOF() && depth > 0) {
      int32_t c = LA;
      if (c == open || c == close) {
        int run = 0;
        while (LA == c && run < count && !AT_EOF()) {
          ADV();
          run++;
        }
        if (run == count) depth += c == open ? 1 : -1;
      } else {
        ADV();
      }
    }
  } else {
    while (!AT_EOF() && LA != '\n') ADV();
  }
  END();
  s->flags |= F_AFTER_COMMENT;
  return COMMENT;
}

// ----------------------------------------------------------------------- Pod

// A block whose first line is a heading.
static bool pod_heading_name(const char *name, int len) {
  if (len >= 4 && strncmp(name, "head", 4) == 0) return true;
  for (int i = 0; i < len; i++) {
    if (!is_upper((unsigned char)name[i])) return false;
  }
  return len > 1;
}

static int read_pod_name(TSLexer *l, char *name, int size) {
  int len = 0;
  while ((is_word(LA) || LA == '-') && !AT_EOF()) {
    if (len < size - 1) name[len++] = (LA < 0x80) ? (char)LA : '\x01';
    ADV();
    END();
  }
  name[len] = 0;
  return len;
}

// After the "=" of a directive, at its name's first letter. block: the Pod
// block it is in, if any.
static int scan_pod_directive(Scanner *s, TSLexer *l, Ctx *block) {
  char name[24];
  int len = read_pod_name(l, name, sizeof name);
  bool begin = strcmp(name, "begin") == 0, end = strcmp(name, "end") == 0, para = strcmp(name, "for") == 0;
  if (begin || end || para) {
    while (is_hspace(LA)) ADV();
    char type[24];
    read_pod_name(l, type, sizeof type);
  }
  if (block) {
    block->flags &= (uint8_t)~D_BOL;
    if (begin && block->depth < 0xFFFF) {
      block->depth++;
    } else if (end) {
      if (block->depth > 1) {
        block->depth--;
      } else if (block->flags & D_DELIMITED) {
        pop(s);
        s->prev = P_START;
      }
    } else if (!begin && !para && pod_heading_name(name, len)) {
      block->flags |= D_HEADING;
    }
    return POD_DIRECTIVE;
  }
  if (end) return POD_DIRECTIVE;
  uint8_t flags = begin ? D_DELIMITED : strcmp(name, "finish") == 0 ? D_FINISH : D_PARAGRAPH;
  if (!begin && !para && pod_heading_name(name, len)) flags |= D_HEADING;
  push(s, C_POD, 0, 0, flags);
  s->prev = P_START;
  return POD_DIRECTIVE;
}

static int scan_pod(Scanner *s, TSLexer *l) {
  Ctx *block = top(s);
  if (block->flags & D_HEADING) {
    block->flags &= (uint8_t)~D_HEADING;
    while (is_hspace(LA)) PASS();
    if (!AT_EOF() && LA != '\n') {
      while (!AT_EOF() && LA != '\n') ADV();
      END();
      return POD_HEADING;
    }
  }
  bool text = false;
  if (block->flags & D_BOL) {
    while (is_hspace(LA) || LA == '\r') PASS();
    if (AT_EOF()) return NOTHING;
    if (LA == '\n') {
      // A blank line ends a paragraph block.
      if (block->flags & D_PARAGRAPH) {
        pop(s);
        return AGAIN;
      }
    } else if (LA == '=') {
      ADV();
      END();
      if (is_alpha(LA)) {
        if (block->flags & D_PARAGRAPH) {
          pop(s);
          return scan_pod_directive(s, l, NULL);
        }
        return scan_pod_directive(s, l, block);
      }
      text = true;
    }
  }
  block->flags &= (uint8_t)~D_BOL;
  for (;;) {
    while (!AT_EOF() && LA != '\n') {
      ADV();
      text = true;
    }
    END();
    if (AT_EOF()) return text ? POD : NOTHING;
    ADV();
    END();
    text = true;
    // The next line: a directive, or the blank line that ends a paragraph,
    // is another token's.
    while (is_hspace(LA) || LA == '\r') ADV();
    if (AT_EOF()) break;
    if (LA == '\n') {
      if (block->flags & D_PARAGRAPH) break;
    } else if (LA == '=') {
      ADV();
      if (is_alpha(LA)) break;
    }
  }
  block->flags |= D_BOL;
  return POD;
}

// ------------------------------------------------------------------- strings

static int scan_string(Scanner *s, TSLexer *l, bool has);

// A backslash escape in a string that has them all. At the backslash.
static int scan_escape(TSLexer *l) {
  ADV();
  int32_t c = LA;
  if (AT_EOF()) {
    END();
    return ESCAPE;
  }
  ADV();
  if (one_of(c, "xXoOcC")) {
    if (LA == '[') {
      for (int n = 0; n < 80 && !AT_EOF() && LA != ']' && LA != '\n'; n++) ADV();
      if (LA == ']') ADV();
    } else {
      for (int n = 0; n < 8 && is_hex(LA); n++) ADV();
    }
  }
  END();
  return ESCAPE;
}

// A variable in a string. At the sigil. 0: it isn't one, and what was read
// is the string's own text (none of it could end the string).
static int scan_interpolated(TSLexer *l, Ctx *str) {
  int32_t sigil = LA, stop = str->close;
  ADV();
  int32_t c = LA;
  if (c == stop || AT_EOF()) return 0;
  int token = VARIABLE;
  if (c == '(' && (sigil == '$' || sigil == '@')) {
    END();
    str->extra |= X_AFTER_VAR;
    return OPERATOR;
  }
  if (sigil == '$') {
    if (is_digit(c)) {
      while (is_digit(LA)) ADV();
      END();
      str->extra |= X_AFTER_VAR;
      return SPECIAL_VARIABLE;
    }
    if (c == '<') {
      ADV();
      int n = 0;
      while ((is_word(LA) || LA == '-') && LA != stop && n < 80) {
        ADV();
        n++;
      }
      if (n == 0 || LA != '>' || LA == stop) return 0;
      ADV();
      END();
      str->extra |= X_AFTER_VAR;
      return VARIABLE;
    }
    if (c == '/') {
      ADV();
      if (LA != '<' && LA != '[') return 0;
      END();
      str->extra |= X_AFTER_VAR;
      return SPECIAL_VARIABLE;
    }
  }
  if (one_of(c, "*?!.^:=~")) {
    ADV();
    if (!is_alpha(LA) || LA == stop) {
      if (sigil == '$' && c == '!') {
        END();
        return SPECIAL_VARIABLE;
      }
      return 0;
    }
    token = twigil_kind(c);
  } else if (!is_alpha(c)) {
    return 0;
  }
  Word w;
  read_word(l, &w, stop);
  if (word_is(&w, "_")) token = SPECIAL_VARIABLE;
  if (sigil != '$') {
    // An array, a hash or a routine is interpolated only with a subscript
    // or a call after it.
    if (w.dangling || w.colons || !postfix_follows(l, stop, sigil == '@' ? "[" : sigil == '%' ? "{<" : "(")) return 0;
  }
  str->extra |= X_AFTER_VAR;
  return token;
}

// Starts a heredoc's text, at the new line that begins it.
static int scan_heredoc_start(Scanner *s, TSLexer *l) {
  Heredoc h = s->heredoc[0];
  s->heredocs--;
  memmove(&s->heredoc[0], &s->heredoc[1], sizeof(Heredoc) * (MAX_HEREDOCS - 1));
  memset(&s->heredoc[MAX_HEREDOCS - 1], 0, sizeof(Heredoc));
  ADV();
  END();
  Heredoc line = read_terminator(l, 0);
  if (line.hash == h.hash && line.len == h.len) {
    END();
    return STRING;
  }
  Ctx *c = push(s, C_STRING, 0, 0, h.flags | S_HEREDOC);
  if (c) {
    c->hash = h.hash;
    c->len = h.len;
  }
  return STRING;
}

// Inside a string. has: the token already has characters (its opening
// delimiter).
static int scan_string(Scanner *s, TSLexer *l, bool has) {
  Ctx *str = top(s);
  bool heredoc = (str->flags & S_HEREDOC) != 0;
  if (has) END();
  if (!has && (str->extra & (X_AFTER_VAR | X_AFTER_DOT))) {
    uint8_t extra = str->extra;
    str->extra &= (uint8_t)~(X_AFTER_VAR | X_AFTER_DOT);
    int32_t c = LA;
    bool closes = !heredoc && c == str->close;
    if ((extra & X_AFTER_DOT) && is_alpha(c) && !closes) {
      Word w;
      read_word(l, &w, str->close);
      str->extra |= X_AFTER_VAR;
      return METHOD;
    }
    if (closes || AT_EOF()) {
      // (Its end, below.)
    } else if (c == '[' || c == '(' || c == '{') {
      ADV();
      END();
      push(s, C_CODE, c, closer(c), K_POSTFIX);
      s->prev = P_OP;
      s->last_op = 0;
      return PUNCTUATION;
    } else if (c == '<') {
      // A subscript of one word.
      ADV();
      int n = 0;
      while (!AT_EOF() && !is_space(LA) && !one_of(LA, "<>$@%&{}\\\"") && LA != str->close && n < 80) {
        ADV();
        n++;
      }
      if (n > 0 && LA == '>' && LA != str->close) {
        ADV();
        END();
        str->extra |= X_AFTER_VAR;
        return STRING;
      }
      END();
      has = true;
    } else if (c == '.') {
      ADV();
      END();
      has = true;
      if (is_alpha(LA) && LA != str->close) {
        if (call_follows(l, str->close)) {
          str->extra |= X_AFTER_DOT;
          return OPERATOR;
        }
        // (What was looked at may hold the end of the string: it is read
        // again, from the ".".)
        return STRING;
      }
    }
  }
  for (;;) {
    if (AT_EOF()) {
      if (has) return STRING;
      pop(s);
      return NOTHING;
    }
    int32_t c = LA;
    if (heredoc) {
      if (c == '\n') {
        ADV();
        END();
        has = true;
        Heredoc line = read_terminator(l, 0);
        if (line.hash == str->hash && line.len == str->len) {
          END();
          pop(s);
          return STRING;
        }
        // Not its end. With nothing to interpolate the line is text as it
        // is; else it is read again, for what it holds.
        if (!(str->flags & S_QQ)) {
          END();
          continue;
        }
        return STRING;
      }
    } else if (c == str->close || ((str->extra & X_ALT) && (c == 0x2018 || c == 0x201C))) {
      if (has && str->count > 1) return STRING;
      int run = 0;
      while (LA == c && run < str->count && !AT_EOF()) {
        ADV();
        run++;
      }
      END();
      has = true;
      if (run < str->count) continue;
      if (str->depth > 1) {
        str->depth--;
        continue;
      }
      int32_t open = str->open, close = str->close;
      bool then = (str->extra & X_THEN) != 0;
      pop(s);
      if (then) {
        // tr's second half, in the same delimiters.
        if (!open) {
          push(s, C_STRING, 0, close, S_BACKSLASH);
        } else if (LA == open) {
          ADV();
          END();
          push(s, C_STRING, open, close, S_BACKSLASH);
        }
      }
      Ctx *t = top(s);
      if (!t || t->kind == C_CODE) {
        s->prev = P_TERM;
        s->last_op = 0;
      }
      return STRING;
    } else if (str->open && c == str->open) {
      int run = 0;
      while (LA == c && run < str->count && !AT_EOF()) {
        ADV();
        run++;
      }
      END();
      has = true;
      if (run == str->count && str->depth < 0xFFFF) str->depth++;
      continue;
    }
    if (c == '\\' && (str->flags & S_BACKSLASH)) {
      if (has) return STRING;
      return scan_escape(l);
    }
    if (c == '\\' && (str->flags & S_QUOTE_ESCAPES)) {
      if (has) return STRING;
      ADV();
      if (!AT_EOF() && !heredoc && (LA == '\\' || LA == str->close || (str->open && LA == str->open))) {
        ADV();
        END();
        return ESCAPE;
      }
      END();
      has = true;
      continue;
    }
    if ((c == '$' && (str->flags & S_SCALAR)) || (c == '@' && (str->flags & S_ARRAY)) || (c == '%' && (str->flags & S_HASH)) || (c == '&' && (str->flags & S_FUNCTION))) {
      if (has) return STRING;
      int token = scan_interpolated(l, str);
      if (token) return token;
      END();
      has = true;
      continue;
    }
    if (c == '{' && (str->flags & S_CLOSURE)) {
      if (has) return STRING;
      ADV();
      END();
      push(s, C_CODE, '{', '}', 0);
      s->prev = P_START;
      s->last_op = 0;
      return PUNCTUATION;
    }
    ADV();
    END();
    has = true;
  }
}

// Opens a string in code, its opening delimiter read, and reads on.
static int open_string(Scanner *s, TSLexer *l, int32_t open, int32_t close, uint8_t flags, uint8_t count, uint8_t extra) {
  Ctx *c = push(s, C_STRING, open, close, flags);
  if (!c) {
    END();
    return emit(s, STRING, P_TERM);
  }
  c->count = count ? count : 1;
  c->extra = extra;
  s->last_op = 0;
  return scan_string(s, l, true);
}

// -------------------------------------------------------------------- regex

static int scan_regex(Scanner *s, TSLexer *l) {
  Ctx *rx = top(s);
  uint8_t was = rx->flags;
  rx->flags &= (uint8_t)~(R_QUANT | R_ANGLE | R_FRESH);
  while (is_space(LA) && !AT_EOF()) {
    PASS();
    was &= (uint8_t)~R_ANGLE;
  }
  if (AT_EOF()) return NOTHING;
  int32_t c = LA;

  if (c == rx->close) {
    ADV();
    END();
    if (rx->open && rx->depth > 1) {
      rx->depth--;
      return OPERATOR;
    }
    int32_t close = rx->close;
    // (A closing bracket ends it; any other character began it too.)
    bool brackets = close == '}' || close == ']' || close == '>' || close == ')' || close == 0xBB;
    pop(s);
    if ((was & R_SUBST) && !brackets) {
      // The replacement: a string to the same delimiter.
      push(s, C_STRING, 0, close, S_QQ);
      return REGEX;
    }
    Ctx *t = top(s);
    if (!t || t->kind == C_CODE) {
      s->prev = (was & R_BLOCK) ? P_CLOSE_BRACE : P_TERM;
      s->last_op = 0;
    }
    return (was & R_BLOCK) ? PUNCTUATION : REGEX;
  }

  if (was & R_P5) {
    if (c == '\\') {
      ADV();
      if (!AT_EOF()) ADV();
      END();
      return ESCAPE;
    }
    while (!AT_EOF() && LA != '\\' && LA != rx->close) ADV();
    END();
    return REGEX;
  }

  switch (c) {
    case '#': {
      int token = scan_comment(s, l);
      s->flags &= (uint8_t)~F_AFTER_COMMENT;
      return token;
    }
    case '\\': return scan_escape(l);
    case '\'':
      ADV();
      while (!AT_EOF() && LA != '\'') {
        if (LA == '\\') ADV();
        if (!AT_EOF()) ADV();
      }
      if (LA == '\'') ADV();
      END();
      return STRING;
    case 0x2018: // ‘ ’
    case 0x201A: // ‚ ’ or ‚ ‘
    case 0x300C: // 「 」
    case 0xFF62: {
      int32_t close = closer(c);
      ADV();
      while (!AT_EOF() && LA != close && !(c == 0x201A && LA == 0x2018)) ADV();
      if (!AT_EOF()) ADV();
      END();
      return STRING;
    }
    case '"':
    case 0x201C: // “ ”
    case 0x201E: { // „ ” or „ “
      ADV();
      Ctx *str = push(s, C_STRING, 0, c == '"' ? c : 0x201D, S_QQ);
      if (!str) {
        END();
        return STRING;
      }
      if (c == 0x201E) str->extra = X_ALT;
      return scan_string(s, l, true);
    }
    case '{':
      ADV();
      END();
      push(s, C_CODE, '{', '}', 0);
      s->prev = P_START;
      s->last_op = 0;
      return PUNCTUATION;
    case '(':
      ADV();
      END();
      if (was & R_ANGLE) {
        // A rule's arguments.
        push(s, C_CODE, '(', ')', 0);
        s->prev = P_OP;
        s->last_op = 0;
        return PUNCTUATION;
      }
      return OPERATOR;
    case '<': {
      ADV();
      END();
      int32_t n = LA;
      if (n == '<') {
        ADV();
        END();
        return REGEX_ANCHOR;
      }
      if (is_space(n)) {
        // Words to match, any of them.
        for (int count = 0; count < 400 && !AT_EOF() && LA != '>' && LA != '\n'; count++) ADV();
        if (LA == '>') {
          ADV();
          END();
          return STRING;
        }
        return OPERATOR;
      }
      // <.ws>, <?before>, <-[a]>, <.-["]>
      bool dot = n == '.';
      if (dot) {
        ADV();
        n = LA;
      }
      bool sign = n == '+' || n == '-' || n == '!' || n == '?';
      if (sign) ADV();
      // <- [/]>
      while ((n == '+' || n == '-') && is_hspace(LA)) ADV();
      if (LA == '[' || (LA == ':' && !dot) || (sign && (n == '+' || n == '-') && is_alpha(LA))) {
        // A character class: sets added and taken away, to the ">".
        for (int count = 0; count < 2000 && !AT_EOF() && LA != '>' && LA != '\n'; count++) {
          if (LA == '[') {
            while (!AT_EOF() && LA != ']' && count++ < 2000) {
              if (LA == '\\') ADV();
              if (!AT_EOF()) ADV();
            }
          } else if (LA == '\\') {
            ADV();
          }
          if (!AT_EOF()) ADV();
        }
        if (LA == '>') {
          ADV();
          END();
          return CHARACTER_CLASS;
        }
        if (rx->open == '<' && rx->depth < 0xFFFF) rx->depth++;
        return OPERATOR;
      }
      if (sign || dot) END();
      if (n == '(') {
        ADV();
        END();
        return OPERATOR;
      }
      if (rx->open == '<' && rx->depth < 0xFFFF) rx->depth++;
      rx->flags |= R_ANGLE;
      return OPERATOR;
    }
    case '$': {
      ADV();
      END();
      int32_t n = LA;
      if (n == rx->close) return REGEX_ANCHOR;
      if (n == '<') {
        ADV();
        int count = 0;
        while ((is_word(LA) || LA == '-') && count < 80) {
          ADV();
          count++;
        }
        if (count > 0 && LA == '>') {
          ADV();
          END();
          return VARIABLE;
        }
        return REGEX_ANCHOR;
      }
      if (is_digit(n)) {
        while (is_digit(LA)) ADV();
        END();
        return SPECIAL_VARIABLE;
      }
      if (n == '/') {
        ADV();
        END();
        return SPECIAL_VARIABLE;
      }
      // $(...) is code, not the end of the string.
      if (n == '(') return OPERATOR;
      int token = VARIABLE;
      if (one_of(n, "!*?")) {
        ADV();
        if (!is_alpha(LA)) return REGEX_ANCHOR;
        token = twigil_kind(n);
      } else if (!is_alpha(n)) {
        if (n == '$') {
          ADV();
          END();
        }
        return REGEX_ANCHOR;
      }
      Word w;
      read_word(l, &w, rx->close);
      return word_is(&w, "_") ? SPECIAL_VARIABLE : token;
    }
    case '@': {
      ADV();
      END();
      if (!is_alpha(LA)) return OPERATOR;
      Word w;
      read_word(l, &w, rx->close);
      return VARIABLE;
    }
    case ':': {
      ADV();
      END();
      if (LA == ':') {
        while (LA == ':') ADV();
        END();
        return OPERATOR;
      }
      if (LA == '!') ADV();
      if (!is_alpha(LA)) return OPERATOR;
      Word w;
      // (:s'abc': the quote is no part of the adverb.)
      read_word(l, &w, '\'');
      if (word_in(&w, REGEX_SCOPES)) {
        // A declaration, to its ";".
        push(s, C_CODE, 0, ';', 0);
        s->prev = P_OP;
        s->last_op = 0;
        return SCOPE_DECLARATOR;
      }
      rx->flags |= R_ANGLE;
      return REGEX_ADVERB;
    }
    case '*':
      ADV();
      if (LA == '*') {
        ADV();
        rx->flags |= R_QUANT;
      }
      END();
      // (A proto's {*} repeats nothing.)
      return (was & R_FRESH) ? OPERATOR : REGEX_QUANTIFIER;
    default: break;
  }
  if (rx->open && c == rx->open && rx->open != '<') {
    ADV();
    END();
    if (rx->depth < 0xFFFF) rx->depth++;
    return OPERATOR;
  }
  if ((was & R_QUANT) && (is_digit(c) || c == '.' || c == '^')) {
    rx->flags |= R_QUANT;
    if (is_digit(c)) {
      while (is_digit(LA)) ADV();
      END();
      return NUMBER;
    }
    ADV();
    END();
    return OPERATOR;
  }
  if (is_word(c)) {
    if ((was & R_ANGLE) && is_alpha(c)) {
      Word w;
      read_word(l, &w, rx->close);
      rx->flags |= R_ANGLE;
      return CALL;
    }
    while (is_word(LA) && LA != rx->close && !AT_EOF()) ADV();
    END();
    return REGEX;
  }
  ADV();
  END();
  if ((was & R_ANGLE) && one_of(c, ".=&?!|~")) rx->flags |= R_ANGLE;
  if (c == '^' || c == 0xAB || c == 0xBB) return REGEX_ANCHOR;
  // (After "<" these belong to an assertion: <?before>, <+alpha>.)
  if (!(was & R_ANGLE) && one_of(c, "+?%")) return REGEX_QUANTIFIER;
  return OPERATOR;
}

// --------------------------------------------------------------------- code

// A number, at its first digit.
static int scan_number(Scanner *s, TSLexer *l) {
  if (LA == '0') {
    ADV();
    END();
    if (one_of(LA, "xobd")) {
      ADV();
      if (is_hex(LA)) {
        while (is_hex(LA) || LA == '_') ADV();
        END();
      }
      return emit(s, NUMBER, P_TERM);
    }
  }
  while (is_digit(LA) || LA == '_') {
    ADV();
    END();
  }
  if (LA == '.') {
    ADV();
    if (!is_digit(LA)) return emit(s, NUMBER, P_TERM);
    while (is_digit(LA) || LA == '_') {
      ADV();
      END();
    }
  }
  if (LA == 'e' || LA == 'E') {
    ADV();
    if (LA == '+' || LA == '-') ADV();
    if (!is_digit(LA)) return emit(s, NUMBER, P_TERM);
    while (is_digit(LA)) {
      ADV();
      END();
    }
  }
  if (LA == 'i') {
    ADV();
    if (!is_word(LA)) END();
  }
  return emit(s, NUMBER, P_TERM);
}

// After "name:", at "<", "«" or "sym": the rest of an operator's name
// (infix:<+>, term:sym<x>). Ends the token after it.
static void scan_extended_name(TSLexer *l) {
  for (int parts = 0; parts < 4; parts++) {
    if (LA == 's') {
      ADV();
      if (LA != 'y') return;
      ADV();
      if (LA != 'm') return;
      ADV();
    }
    if (LA == 0xAB) {
      for (int n = 0; n < 60 && !AT_EOF() && LA != 0xBB && LA != '\n'; n++) ADV();
      if (LA != 0xBB) return;
      ADV();
    } else if (LA == '<') {
      ADV();
      bool found = false, twice = LA == '<';
      for (int n = 0; n < 60 && !AT_EOF() && LA != '\n'; n++) {
        if (twice) {
          // infix:<<(<)>>
          int32_t c = LA;
          ADV();
          if (c == '>' && n > 1 && LA == '>') {
            ADV();
            found = true;
            break;
          }
          continue;
        }
        int32_t c = LA;
        ADV();
        if (c == '>' && n > 0 && (AT_EOF() || is_space(LA) || one_of(LA, "(),;{:.]}"))) {
          found = true;
          break;
        }
      }
      if (!found) return;
    } else {
      return;
    }
    END();
    if (LA != ':') return;
    ADV();
  }
}

// A variable, or the operator its sigil also is. At the sigil.
static int scan_variable(Scanner *s, TSLexer *l, bool space, enum Pos pos) {
  int32_t sigil = LA;
  ADV();
  END();
  int32_t c = LA;
  // >>%<<
  if ((sigil == '%' || sigil == '&') && (c == '<' || c == '>' || c == 0xAB || c == 0xBB) && !is_alpha(c)) {
    bool after = !space && (s->last_op == '>' || s->last_op == '<' || s->last_op == 0xAB || s->last_op == 0xBB);
    if (after || pos != POS_TERM) return emit_op(s, sigil, P_OP);
  }
  if ((sigil == '%' || sigil == '&') && pos != POS_TERM) {
    // "%" and "&" between terms are operators; a variable has white space
    // before it and none after.
    bool variable = space && (is_alpha(c) || one_of(c, "*?!.^") || (sigil == '&' && c == '['));
    if (!variable) {
      if (c == sigil) {
        ADV();
        END();
      }
      return emit_op(s, sigil, P_OP);
    }
  }
  // &[+]: an operator as a routine.
  if (sigil == '&' && c == '[') {
    ADV();
    for (int n = 0; n < 12 && !AT_EOF() && LA != ']' && !is_space(LA); n++) ADV();
    if (LA == ']') {
      ADV();
      END();
      return emit(s, VARIABLE, P_TERM);
    }
    return emit_op(s, sigil, P_OP);
  }
  // $(...) and @$x: the sigil as an operator on what follows.
  if (c == '(' || c == '$' || ((c == '@' || c == '%') && sigil != c)) return emit_op(s, 0, P_OP);
  if (c == '<' && sigil != '&') {
    // $<name>
    ADV();
    int n = 0;
    while ((is_word(LA) || LA == '-') && n < 80) {
      ADV();
      n++;
    }
    if (n > 0 && LA == '>') {
      ADV();
      END();
    }
    return emit(s, VARIABLE, P_TERM);
  }
  if (sigil == '$') {
    if (c == '/' || c == 0xA2) {
      ADV();
      END();
      return emit(s, SPECIAL_VARIABLE, P_TERM);
    }
    if (is_digit(c)) {
      while (is_digit(LA)) ADV();
      END();
      return emit(s, SPECIAL_VARIABLE, P_TERM);
    }
  }
  int token = VARIABLE;
  if (one_of(c, "*?!.^:=~")) {
    ADV();
    if (c == ':' && LA == ':') {
      // $::name
      ADV();
      if (!is_alpha(LA)) {
        END();
        return emit(s, VARIABLE, P_TERM);
      }
    } else if (!is_alpha(LA)) {
      if (sigil == '$' && c == '!') {
        END();
        return emit(s, SPECIAL_VARIABLE, P_TERM);
      }
      return emit(s, VARIABLE, P_TERM);
    } else {
      token = twigil_kind(c);
    }
  } else if (!is_alpha(c)) {
    return emit(s, VARIABLE, P_TERM);
  }
  Word w;
  read_word(l, &w, 0);
  if (word_is(&w, "_")) token = SPECIAL_VARIABLE;
  if (sigil == '&' && w.colons == 1 && word_in(&w, OPERATOR_CATEGORIES)) scan_extended_name(l);
  return emit(s, token, P_TERM);
}

// A quote adverb's letter, as a string's flag.
static uint8_t quote_letter(char c) {
  switch (c) {
    case 's': return S_SCALAR;
    case 'a': return S_ARRAY;
    case 'h': return S_HASH;
    case 'f': return S_FUNCTION;
    case 'c': return S_CLOSURE;
    case 'b': return S_BACKSLASH;
    case 'q': return S_QUOTE_ESCAPES;
    default: return 0;
  }
}

static bool quote_delimiter(int32_t c) { return one_of(c, "/{[<!|^~\"") || c == BACKTICK || c == 0xAB || c == 0x300C || c == 0xFF62; }

// q, qq, Q and their kin, m, rx, s, tr: a word that quotes what follows it
// when a delimiter does. The word is read. AGAIN: it is a name like any
// other, and *lost says its surroundings were read past. FAT: a pair's key.
static int scan_quote_word(Scanner *s, TSLexer *l, const Word *w, bool *lost) {
  enum { QUOTE, MATCH, SUBST, TRANS } kind;
  const char *t = w->text;
  int n = w->len;
  uint8_t flags = 0;
  bool heredoc = false;
  if (!w->whole || w->qualified || w->dangling || w->colons == 2 || n > 4) return AGAIN;
  if (t[0] == 'Q') {
    kind = QUOTE;
    if (n == 1) flags = 0;
    else if (strcmp(t, "Qto") == 0) heredoc = true;
    else if (strcmp(t, "Qqq") == 0) flags = S_QQ;
    else if (strcmp(t, "Qww") == 0 || strcmp(t, "Qw") == 0 || strcmp(t, "Qx") == 0) flags = 0;
    else if (n == 2 && one_of(t[1], "abcfhpsqv")) flags = quote_letter(t[1]);
    else return AGAIN;
  } else if (t[0] == 'q') {
    kind = QUOTE;
    if (n == 1) {
      flags = S_QUOTE_ESCAPES;
    } else if (strcmp(t, "qq") == 0) {
      flags = S_QQ;
    } else if (strcmp(t, "qto") == 0) {
      flags = S_QUOTE_ESCAPES;
      heredoc = true;
    } else if (strcmp(t, "qqto") == 0) {
      flags = S_QQ;
      heredoc = true;
    } else if (strcmp(t, "qww") == 0) {
      flags = S_QUOTE_ESCAPES;
    } else if (strcmp(t, "qqw") == 0 || strcmp(t, "qqww") == 0 || strcmp(t, "qqx") == 0 || strcmp(t, "qqp") == 0) {
      flags = S_QQ;
    } else if (n == 2 && one_of(t[1], "abcfhpsvwx")) {
      flags = S_QUOTE_ESCAPES | quote_letter(t[1]);
    } else {
      return AGAIN;
    }
  } else if (strcmp(t, "m") == 0 || strcmp(t, "mm") == 0 || strcmp(t, "ms") == 0 || strcmp(t, "rx") == 0) {
    kind = MATCH;
  } else if (strcmp(t, "s") == 0 || strcmp(t, "ss") == 0 || strcmp(t, "S") == 0) {
    kind = SUBST;
  } else if (strcmp(t, "tr") == 0 || strcmp(t, "TR") == 0) {
    kind = TRANS;
  } else {
    return AGAIN;
  }
  // What follows decides, and most of what can follow a name says no at
  // once, with nothing read.
  bool rx = t[0] == 'r';
  if (w->colons == 0) {
    int32_t c = w->after;
    if (is_hspace(c)) {
      if (kind != QUOTE && kind != SUBST && !rx) return AGAIN;
    } else if (!quote_delimiter(c)) {
      return AGAIN;
    }
  }
  *lost = true;
  bool colon = w->colons == 1, spaced = false, adverbs = false, p5 = false;
  for (int guard = 0; guard < 12; guard++) {
    if (!colon) {
      while (is_hspace(LA)) {
        ADV();
        spaced = true;
      }
      if (LA != ':') break;
      ADV();
    }
    colon = false;
    bool no = false;
    if (LA == '!') {
      ADV();
      no = true;
    }
    if (!is_word(LA)) return AGAIN;
    char name[16];
    int len = 0;
    while (is_word(LA) && !AT_EOF()) {
      if (len < (int)sizeof name - 1) name[len++] = LA < 0x80 ? (char)LA : '\x01';
      ADV();
    }
    name[len] = 0;
    uint8_t bit = 0;
    if (strcmp(name, "to") == 0 || strcmp(name, "heredoc") == 0) heredoc = true;
    else if (strcmp(name, "qq") == 0 || strcmp(name, "double") == 0) bit = S_QQ;
    else if (strcmp(name, "q") == 0 || strcmp(name, "single") == 0) bit = S_QUOTE_ESCAPES;
    else if (strcmp(name, "scalar") == 0) bit = S_SCALAR;
    else if (strcmp(name, "array") == 0) bit = S_ARRAY;
    else if (strcmp(name, "hash") == 0) bit = S_HASH;
    else if (strcmp(name, "function") == 0) bit = S_FUNCTION;
    else if (strcmp(name, "closure") == 0) bit = S_CLOSURE;
    else if (strcmp(name, "backslash") == 0) bit = S_BACKSLASH;
    else if (strcmp(name, "P5") == 0 || strcmp(name, "Perl5") == 0) p5 = true;
    else if (len == 1 && kind == QUOTE) bit = quote_letter(name[0]) & (uint8_t)~S_QUOTE_ESCAPES;
    if (kind == QUOTE) flags = no ? (uint8_t)(flags & ~bit) : (uint8_t)(flags | bit);
    if (LA == '(') {
      int depth = 0;
      for (int k = 0; k < 200 && !AT_EOF() && LA != '\n'; k++) {
        if (LA == '(') depth++;
        if (LA == ')' && --depth == 0) {
          ADV();
          break;
        }
        ADV();
      }
    }
    adverbs = true;
    spaced = false;
  }
  int32_t open = LA;
  if (open == '=' && spaced && !adverbs) {
    ADV();
    return LA == '>' ? FAT : AGAIN;
  }
  if (AT_EOF() || !(quote_delimiter(open) || (open == '(' && spaced) || (open == '\'' && adverbs))) return AGAIN;
  if (spaced && !adverbs) {
    if (kind == QUOTE && !one_of(open, "/{[<(") && open != 0xAB) return AGAIN;
    if (kind == MATCH && !one_of(open, "/{[")) return AGAIN;
    if (kind == SUBST && !one_of(open, "{[")) return AGAIN;
    if (kind == TRANS) return AGAIN;
  }
  int32_t close = closer(open);
  uint8_t count = 0;
  if (close) {
    while (LA == open && count < 8) {
      ADV();
      count++;
    }
  } else {
    ADV();
    count = 1;
  }
  if (heredoc && kind == QUOTE) {
    Heredoc h = read_terminator(l, close ? close : open);
    for (int k = 0; k < count; k++) {
      if (LA != (close ? close : open) || AT_EOF()) return AGAIN;
      ADV();
    }
    END();
    if (s->heredocs < MAX_HEREDOCS) {
      h.flags = flags;
      s->heredoc[s->heredocs++] = h;
    }
    return emit(s, STRING, P_TERM);
  }
  END();
  s->last_op = 0;
  if (kind == QUOTE) return open_string(s, l, close ? open : 0, close ? close : open, flags, count, 0);
  if (kind == TRANS) return open_string(s, l, close ? open : 0, close ? close : open, S_BACKSLASH, count, X_THEN);
  // A regex in braces nests no braces of its own: each is a block of code.
  if (!push(s, C_REGEX, close && open != '{' ? open : 0, close ? close : open, (uint8_t)((p5 ? R_P5 : 0) | (kind == SUBST ? R_SUBST : 0)))) return emit(s, REGEX, P_TERM);
  return REGEX;
}

// A name in code, at its first letter.
static int scan_word(Scanner *s, TSLexer *l, bool space, bool newline) {
  uint8_t prev = s->prev;
  enum Pos pos = position(s, newline);
  bool after_backslash = s->last_op == '\\' && !space;
  bool statement = prev == P_START || (prev == P_CLOSE_BRACE && newline);
  int32_t first = LA;
  Word w;
  read_word(l, &w, 0);

  if (prev == P_DOT) return emit(s, METHOD, P_TERM);

  bool lost = false, fat = false;
  // (No quote stands where an operator is due: $i S< 5.)
  if (pos != POS_OP && prev != P_DECL_NAME && prev != P_DECL_TYPE && prev != P_DECL_CONST && prev != P_DECL_ENUM && prev != P_IS && !after_backslash) {
    int token = scan_quote_word(s, l, &w, &lost);
    if (token == FAT) fat = true;
    else if (token != AGAIN) return token;
  }

  // What follows it on its line.
  int32_t after = w.after, next = w.after;
  bool gap = false;
  if (!lost && !w.dangling && w.colons == 0) {
    while (is_hspace(LA)) {
      ADV();
      gap = true;
    }
    next = LA;
    if (next == '=') {
      ADV();
      // (Z=> is an operator made of two.)
      fat = LA == '>' && (gap || !(w.len == 1 && one_of(first, "XZR")));
    }
  }
  if (lost) after = next = 0;
  bool call = after == '(' && !w.dangling && w.colons == 0;
  // name => value
  if (fat) return emit(s, PAIR_KEY, P_TERM);

  switch (prev) {
    case P_DECL_MULTI:
      if (word_in(&w, ROUTINE_DECLARATORS)) return emit(s, ROUTINE_DECLARATOR, P_DECL_NAME);
      if (word_in(&w, REGEX_DECLARATORS)) {
        s->flags |= F_REGEX_DECL;
        return emit(s, ROUTINE_DECLARATOR, P_DECL_NAME);
      }
      // fall through
    case P_DECL_NAME:
      if (w.colons == 1 && !lost) scan_extended_name(l);
      return emit(s, FUNCTION, P_WORD);
    case P_DECL_TYPE: return emit(s, TYPE, P_WORD);
    case P_DECL_ENUM: return emit(s, TYPE, P_ENUM_NAME);
    case P_DECL_CONST: return emit(s, CONSTANT, P_WORD);
    case P_IS: return emit(s, w.qualified || (word_capital(&w) && !word_all_caps(&w)) ? TYPE : TRAIT_NAME, P_KEY);
    case P_USE:
      if (word_in(&w, PRAGMAS)) return emit(s, PRAGMA, P_OP);
      break;
    default: break;
  }

  // v6, v6.d, v1.2.3+
  if (pos != POS_OP && w.whole && w.len >= 2 && w.text[0] == 'v' && !w.qualified && !w.dangling && w.colons == 0 && !lost) {
    bool version = true;
    for (int i = 1; i < w.len; i++) version = version && is_digit((unsigned char)w.text[i]);
    if (version) {
      // (With no gap nothing was looked past: the lexer is at the ".".)
      if (!gap && after == '.') {
        for (int parts = 0; parts < 8 && LA == '.'; parts++) {
          ADV();
          if (!is_word(LA) && LA != '*') break;
          while (is_word(LA) || LA == '*') ADV();
          END();
        }
        if (LA == '+') {
          ADV();
          END();
        }
      }
      return emit(s, VERSION, P_TERM);
    }
  }

  if (!w.qualified && w.whole) {
    if (word_in(&w, CONTROL_ROUTINES)) return emit(s, CONTROL_FLOW, P_OP);
    if (word_in(&w, WORD_OPERATORS)) return emit(s, WORD_OPERATOR, P_OP);
    if (!call) {
      if (word_in(&w, ROUTINE_DECLARATORS)) return emit(s, ROUTINE_DECLARATOR, P_DECL_NAME);
      if (word_in(&w, MULTI_DECLARATORS)) return emit(s, ROUTINE_DECLARATOR, P_DECL_MULTI);
      if (word_in(&w, REGEX_DECLARATORS) && (is_alpha(next) || next == '{')) {
        s->flags |= F_REGEX_DECL;
        return emit(s, ROUTINE_DECLARATOR, P_DECL_NAME);
      }
      if (word_in(&w, TYPE_DECLARATORS) && (is_alpha(next) || next == '{' || next == ':')) return emit(s, PACKAGE_DECLARATOR, P_DECL_TYPE);
      if (word_is(&w, "enum")) return emit(s, PACKAGE_DECLARATOR, P_DECL_ENUM);
      if (word_is(&w, "constant")) return emit(s, SCOPE_DECLARATOR, P_DECL_CONST);
      if (word_in(&w, USE_WORDS) && (is_alpha(next) || !word_is(&w, "no"))) return emit(s, IMPORT, P_USE);
      if (word_in(&w, SCOPE_WORDS)) return emit(s, SCOPE_DECLARATOR, P_OP);
      if (word_in(&w, FLOW_WORDS)) return emit(s, CONTROL_FLOW, P_OP);
      if (word_in(&w, STATEMENT_PREFIXES)) return emit(s, STATEMENT_PREFIX, P_OP);
      if (word_is(&w, "is")) {
        // A trait, but Test's is() where a statement begins.
        if (!statement && is_alpha(next)) return emit(s, TRAIT, P_IS);
        return emit(s, CALL, P_CALL);
      }
      if (word_in(&w, TRAIT_WORDS)) return emit(s, TRAIT, P_OP);
      if (word_in(&w, PHASERS) && gap && !one_of(next, ";,)=")) return emit(s, PHASER, P_OP);
    }
    if ((pos == POS_OP || prev == P_WORD) && word_in(&w, INFIX_WORDS)) return emit(s, WORD_OPERATOR, P_OP);
    if (word_in(&w, CONSTANTS)) return emit(s, CONSTANT, P_TERM);
    if (word_is(&w, "self")) return emit(s, SELF, P_TERM);
    // The operators that work on operators: X, Z, R alone, or before a
    // word operator (Xeq, Zcmp).
    if (one_of(w.text[0], "XZRS") && w.colons != 2 && ((pos != POS_TERM && space) || (s->flags & F_HYPER))) {
      if (w.len == 1) {
        // Z+, X~, R/: the operator it works on is part of it.
        if (!lost && !gap && one_of(after, "+-*/%~<>=!|&^?,")) {
          int32_t last = after;
          while (one_of(LA, "+-*/%~<>=!|&^?,")) {
            last = LA;
            ADV();
          }
          END();
          return emit_op_as(s, META_OPERATOR, last, P_OP);
        }
        if (w.text[0] != 'S') return emit(s, WORD_OPERATOR, P_OP);
      }
      if (w.len > 1 && in_list(w.text + 1, w.len - 1, META_WORDS)) return emit(s, WORD_OPERATOR, P_OP);
    }
    // infix:<+>(1, 2)
    if (w.colons == 1 && !lost && word_in(&w, OPERATOR_CATEGORIES) && (LA == '<' || LA == 0xAB)) {
      scan_extended_name(l);
      return emit(s, CALL, P_WORD);
    }
  }
  if (w.len == 1 && (first == 0x3C0 || first == 0x3C4 || first == 0x1D452)) return emit(s, CONSTANT, P_TERM); // π τ 𝑒

  // LABEL: where a statement begins.
  if (w.colons == 1 && !lost && is_upper(first) && statement && (is_space(LA) || AT_EOF())) return emit(s, LABEL, P_START);

  // nqp::add_i($a, 1)
  int routine = strncmp(w.text, "nqp::", 5) == 0 ? NQP_OP : CALL;
  if (call) return emit(s, word_capital(&w) ? TYPE : routine, P_WORD);
  if (word_in(&w, NATIVE_TYPES)) return emit(s, TYPE, P_WORD);
  if (word_capital(&w)) {
    if (word_in(&w, CAPITAL_ROUTINES)) return emit(s, CALL, P_CALL);
    if (word_all_caps(&w) && !word_in(&w, CAPITAL_TYPES) && w.colons != 2) return emit(s, CONSTANT, P_TERM);
    // Int:D, Str:U
    if (w.colons == 1 && !lost && one_of(LA, "DU_")) {
      ADV();
      if (!is_word(LA)) END();
    }
    return emit(s, TYPE, P_WORD);
  }
  if (prev == P_USE) return emit(s, w.qualified ? TYPE : IDENTIFIER, P_WORD);
  if (after_backslash) return emit(s, IDENTIFIER, P_TERM);
  if (word_in(&w, ROUTINES)) return emit(s, CALL, P_CALL);
  // A routine called with what follows it, no parentheses between.
  if (pos != POS_OP && gap && (one_of(next, "$@\"'{[(") || is_digit(next) || next == 0x300C || next == 0x201C || next == 0x2018)) return emit(s, routine, P_CALL);
  return emit(s, IDENTIFIER, P_WORD);
}

// "<" in code: the words it quotes, or an operator.
static int scan_angle(Scanner *s, TSLexer *l, bool space, enum Pos pos) {
  bool glued = !space && one_of(s->last_op, "<+~=!");
  ADV();
  END();
  int32_t c = LA;
  // >>-<<: a hyper operator's other half.
  if (c == '<' && !space && (s->last_op || (s->flags & F_HYPER))) {
    ADV();
    END();
    s->flags &= (uint8_t)~F_HYPER;
    return emit_op_as(s, META_OPERATOR, '<', P_OP);
  }
  if (s->prev == P_ENUM_NAME || s->prev == P_DECL_ENUM) pos = POS_TERM;
  bool quote, same_line = false;
  if (c == '=') {
    // <=, <=>
    ADV();
    if (LA == '>') ADV();
    END();
    return emit_op(s, '=', P_OP);
  }
  if (glued || (c == '-' && pos == POS_WORD && space)) {
    quote = false;
  } else if (pos == POS_OP) {
    // A subscript: %h<key>
    quote = !space;
    same_line = true;
  } else if (pos == POS_WORD) {
    quote = !space || !is_space(c);
    same_line = !space;
  } else {
    quote = c != ']';
  }
  if (quote && !same_line && s->angle_block) quote = false;
  if (c == '<') {
    // <<words $and @variables>>
    ADV();
    END();
    if (quote) {
      bool found = false;
      int lines = 0;
      for (int n = 0; n < (same_line ? 400 : 4000) && !AT_EOF(); n++) {
        int32_t ch = LA;
        ADV();
        if (ch == '\n' && (same_line || ++lines > 40)) break;
        if (ch == '>' && LA == '>') {
          found = true;
          break;
        }
      }
      if (found) {
        Ctx *str = push(s, C_STRING, '<', '>', S_QQ);
        if (str) str->count = 2;
        return emit(s, STRING, P_TERM);
      }
      if (!same_line) s->angle_block = 32;
    }
    if (space) s->flags |= F_HYPER;
    return emit_op_as(s, META_OPERATOR, '<', P_OP);
  }
  if (quote) {
    if (find_angle_close(l, same_line)) {
      END();
      return emit(s, STRING, P_TERM);
    }
    if (!same_line) s->angle_block = 32;
  }
  return emit_op(s, '<', P_OP);
}

static int scan_code(Scanner *s, TSLexer *l) {
  bool space = (s->flags & F_AFTER_COMMENT) != 0, newline = false;
  bool line_start = !(s->flags & F_STARTED);
  s->flags &= (uint8_t)~F_AFTER_COMMENT;
  for (;;) {
    if (AT_EOF()) return NOTHING;
    int32_t c = LA;
    if (c == '\n') {
      if (s->heredocs) {
        s->flags |= F_STARTED;
        return scan_heredoc_start(s, l);
      }
      newline = space = line_start = true;
      PASS();
    } else if (is_space(c)) {
      space = true;
      PASS();
    } else {
      break;
    }
  }
  s->flags |= F_STARTED;
  int32_t c = LA;
  enum Pos pos = position(s, newline);
  Ctx *code = top(s);
  if (space) s->flags &= (uint8_t)~F_HYPER;
  // >>+<<, >>/>>: the operator between a hyper operator's halves.
  if ((s->flags & F_HYPER) && one_of(c, "+-*/%&~=!|^?")) {
    while (one_of(LA, "+-*/%&~=!|^?.")) {
      c = LA;
      ADV();
    }
    END();
    return emit_op(s, c, P_OP);
  }

  // "=" where a line begins: a Pod directive, or the operator.
  if (line_start && c == '=') {
    ADV();
    END();
    if (!is_alpha(LA)) return emit_op(s, c, P_OP);
    s->last_op = 0;
    return scan_pod_directive(s, l, NULL);
  }

  switch (c) {
    case '#': return scan_comment(s, l);
    case '\'':
      ADV();
      return open_string(s, l, 0, '\'', S_QUOTE_ESCAPES, 1, 0);
    case '"':
      ADV();
      return open_string(s, l, 0, '"', S_QQ, 1, 0);
    case 0x2018: // ‘ ’
      ADV();
      return open_string(s, l, 0, 0x2019, S_QUOTE_ESCAPES, 1, 0);
    case 0x201A: // ‚ ’ or ‚ ‘
      ADV();
      return open_string(s, l, 0, 0x2019, S_QUOTE_ESCAPES, 1, X_ALT);
    case 0x201C: // “ ”
      ADV();
      return open_string(s, l, 0, 0x201D, S_QQ, 1, 0);
    case 0x2019: // ’ ’ or ’ ‘
      ADV();
      return open_string(s, l, 0, 0x2019, S_QUOTE_ESCAPES, 1, X_ALT);
    case 0x201D: // ” ” or ” “
      ADV();
      return open_string(s, l, 0, 0x201D, S_QQ, 1, X_ALT);
    case 0x201E: // „ ” or „ “
      ADV();
      return open_string(s, l, 0, 0x201D, S_QQ, 1, X_ALT);
    case 0x300C: // 「 」
    case 0xFF62:
      ADV();
      return open_string(s, l, c, closer(c), 0, 1, 0);
    case '$':
    case '@':
    case '%':
    case '&': return scan_variable(s, l, space, pos);
    case '<': return scan_angle(s, l, space, pos);
    case 0xAB: { // «
      bool glued = !space && (s->last_op != 0 || (s->flags & F_HYPER));
      ADV();
      END();
      bool quote = !glued && (pos == POS_TERM || (pos == POS_OP && !space) || (pos == POS_WORD && (!space || !is_space(LA))));
      if (!quote) {
        if (glued) s->flags &= (uint8_t)~F_HYPER;
        else s->flags |= F_HYPER;
        return emit_op_as(s, META_OPERATOR, c, P_OP);
      }
      return open_string(s, l, 0xAB, 0xBB, S_QQ, 1, 0);
    }
    case 0xBB: // »
    case '>':
      ADV();
      if (c == '>') {
        if (LA != '>') {
          if (LA == '=') ADV();
          END();
          return emit_op(s, c, P_OP);
        }
        ADV();
      }
      END();
      // The second half of »+«, or @a».method, or the first half.
      if ((s->flags & F_HYPER) && !space) {
        s->flags &= (uint8_t)~F_HYPER;
        return emit_op_as(s, META_OPERATOR, c, P_OP);
      }
      if (pos == POS_OP && !space) return emit_op_as(s, META_OPERATOR, c, P_TERM);
      s->flags |= F_HYPER;
      return emit_op_as(s, META_OPERATOR, c, P_OP);
    case '/': {
      ADV();
      END();
      int32_t n = LA;
      if (n == '/') {
        ADV();
        END();
        return emit_op(s, c, P_OP);
      }
      bool regex = false;
      if (pos == POS_TERM) {
        regex = n != '=' && n != ']';
      } else if (pos == POS_WORD && space && n != '=' && (s->prev == P_CALL || !is_space(n))) {
        // After a name: a regex if the line closes it.
        for (int k = 0; k < 400 && !AT_EOF() && LA != '\n'; k++) {
          if (LA == '\\') {
            ADV();
          } else if (LA == '/') {
            regex = true;
            break;
          }
          if (!AT_EOF()) ADV();
        }
      }
      if (regex && push(s, C_REGEX, 0, '/', 0)) {
        s->last_op = 0;
        return REGEX;
      }
      return emit_op(s, c, P_OP);
    }
    case '.': {
      ADV();
      END();
      int32_t n = LA;
      if (is_digit(n) && pos == POS_TERM) {
        while (is_digit(LA) || LA == '_') ADV();
        END();
        return emit(s, NUMBER, P_TERM);
      }
      if (n == '.') {
        int dots = 1;
        while (LA == '.') {
          ADV();
          if (dots < 4) dots++;
        }
        END();
        // { ... } is a stub, 1 ... 10 and 1 ^... 10 sequences.
        bool after_caret = !space && s->last_op == '^';
        return emit_op_as(s, dots == 3 && pos == POS_TERM && !after_caret ? STUB : OPERATOR, c, P_OP);
      }
      if (n == '=') {
        ADV();
        END();
        return emit_op(s, c, P_DOT);
      }
      if (one_of(n, "^?+*&!")) {
        ADV();
        if (is_alpha(LA)) {
          END();
          return emit_op(s, c, P_DOT);
        }
        return emit_op(s, c, P_TERM);
      }
      return emit_op(s, c, is_alpha(n) ? P_DOT : P_TERM);
    }
    case ':': {
      ADV();
      END();
      int32_t n = LA;
      if (n == ':') {
        ADV();
        END();
        if (is_alpha(LA)) {
          Word w;
          read_word(l, &w, 0);
          if (word_capital(&w) && w.colons == 1 && one_of(LA, "DU_")) {
            ADV();
            if (!is_word(LA)) END();
          }
          return emit(s, word_capital(&w) ? TYPE : IDENTIFIER, P_WORD);
        }
        if (LA == '?') {
          ADV();
          if (is_alpha(LA)) {
            Word w;
            read_word(l, &w, 0);
            return emit(s, COMPILER_VARIABLE, P_TERM);
          }
          return emit_op(s, c, P_OP);
        }
        if (LA == '=') {
          ADV();
          END();
        }
        return emit_op(s, c, P_OP);
      }
      if (n == '=') {
        ADV();
        END();
        return emit_op(s, c, P_OP);
      }
      if (n == '!') {
        ADV();
        if (!is_alpha(LA)) return emit_op(s, c, P_OP);
        n = LA;
      }
      if (is_alpha(n)) {
        Word w;
        read_word(l, &w, 0);
        return emit(s, PAIR_KEY, P_KEY);
      }
      if (is_digit(n)) {
        // :2nd, or a number's base (:16<FF>)
        while (is_digit(LA)) {
          ADV();
          END();
        }
        if (is_alpha(LA)) {
          Word w;
          read_word(l, &w, 0);
          return emit(s, PAIR_KEY, P_KEY);
        }
        return emit(s, NUMBER, P_KEY);
      }
      return emit_op(s, c, P_OP);
    }
    case '(':
    case '[': {
      ADV();
      END();
      // The set operators in parentheses, (<) and (elem), between terms, and
      // an operator in brackets that reduces a list with it, [+] and [Z=>],
      // where a term is due.
      if (c == '(' ? space && pos != POS_TERM : pos == POS_TERM || (pos == POS_WORD && space)) {
        int n = 0;
        if (c == '(' && (LA == 'e' || LA == 'c')) {
          const char *word = LA == 'e' ? "elem" : "cont";
          while (n < 4 && LA == word[n]) {
            ADV();
            n++;
          }
          if (n != 4) n = 0;
        } else {
          if (c == '[' && LA == '\\') ADV();
          while (c == '[' && one_of(LA, "XZR")) ADV();
          while (n < 4 && one_of(LA, c == '(' ? "<>-|&^+.=" : "+-*/%~<>=!|&^?,.")) {
            ADV();
            n++;
          }
        }
        if (n > 0 && LA == closer(c)) {
          ADV();
          END();
          return emit_op_as(s, c == '[' ? META_OPERATOR : OPERATOR, c, P_OP);
        }
      }
      if (code && code->open == c && code->depth < 0xFFFF) code->depth++;
      return emit(s, PUNCTUATION, P_OP);
    }
    case '{':
      ADV();
      END();
      if (s->flags & F_REGEX_DECL) {
        s->flags &= (uint8_t)~F_REGEX_DECL;
        if (push(s, C_REGEX, 0, '}', R_BLOCK | R_FRESH)) {
          s->last_op = 0;
          return PUNCTUATION;
        }
      }
      // (A declaration in a regex ends at its ";", or at the "}" that
      // would close the regex: braces of its own are counted.)
      if (code && (code->open == c || code->close == ';') && code->depth < 0xFFFF) code->depth++;
      return emit(s, PUNCTUATION, P_START);
    case '}':
      if (code && code->close == ';') {
        if (code->depth <= 1) {
          pop(s);
          return AGAIN;
        }
        code->depth--;
      }
      // fall through
    case ')':
    case ']':
      ADV();
      END();
      if (code && code->close == c) {
        if (code->depth > 1) code->depth--;
        else pop(s);
      }
      return emit(s, PUNCTUATION, c == '}' ? P_CLOSE_BRACE : P_TERM);
    case ';':
      ADV();
      END();
      s->flags &= (uint8_t)~F_REGEX_DECL;
      if (code && code->close == ';') pop(s);
      return emit(s, PUNCTUATION, P_START);
    case ',':
      ADV();
      END();
      return emit(s, PUNCTUATION, P_OP);
    case '!': {
      int token = OPERATOR;
      ADV();
      // !!, !=, !~~
      if (LA == '!') {
        ADV();
        END();
        // The other half of ??, but in !!$x, which is ! twice.
        if (ternary_due(s, pos) || is_space(LA)) token = TERNARY_OPERATOR;
      } else {
        while (LA == '=' || LA == '~') ADV();
      }
      END();
      bool name = is_alpha(LA);
      if (name && s->prev == P_DECL_NAME) return emit_op_as(s, token, c, P_DECL_NAME);
      // self!private, and $a !eq $b
      if (name && pos != POS_TERM) return emit_op_as(s, token, c, space ? P_TERM : P_DOT);
      return emit_op_as(s, token, c, P_OP);
    }
    case '+':
    case '-':
      ADV();
      if (LA == c) {
        ADV();
        if (c == '-' && LA == '>') {
          // --> Type
          ADV();
          END();
          return emit_op_as(s, ARROW, '>', P_OP);
        }
        END();
        // $x++
        return emit_op(s, c, pos == POS_OP && !space ? P_TERM : P_OP);
      }
      if (c == '-' && LA == '>') {
        ADV();
        END();
        return emit_op_as(s, ARROW, '>', P_OP);
      }
      END();
      return emit_op(s, c, P_OP);
    case '*':
      ADV();
      if (LA == '*') ADV();
      END();
      // The term "*" (whatever), or the slurpy before a parameter.
      if (pos == POS_TERM) return emit_op(s, c, is_sigil(LA) ? P_OP : P_TERM);
      if (pos == POS_WORD && space && LA == '.') return emit_op(s, c, P_TERM);
      return emit_op(s, c, P_OP);
    case '^':
      ADV();
      END();
      if (s->prev == P_DECL_NAME && is_alpha(LA)) return emit_op(s, c, P_DECL_NAME);
      return emit_op(s, c, P_OP);
    case 0x221E: // ∞
      ADV();
      END();
      return emit(s, CONSTANT, P_TERM);
    case 0xB2: // ² ³ ¹: a power, after its term
    case 0xB3:
    case 0xB9:
      ADV();
      END();
      return emit(s, OPERATOR, P_TERM);
    default: break;
  }
  if (is_digit(c)) return scan_number(s, l);
  if (is_alpha(c)) return scan_word(s, l, space, newline);
  if (c >= 0x2070 && c <= 0x207F) {
    // ⁴, ⁿ, ⁻¹
    ADV();
    END();
    return emit(s, OPERATOR, P_TERM);
  }
  ADV();
  // The operators of several characters that hold nothing a term could
  // begin with: ==, =>, ~~, ??, ||, ^^, =:=
  int token = OPERATOR;
  if (one_of(c, "=~?|^")) {
    int marks = c == '?', len = 1; // how many "?" it begins with
    while (one_of(LA, "=~?|^") || (LA == '>' && c == '=')) {
      c = LA;
      if (c == '?' && marks == len && marks < 4) marks++;
      if (len < 8) len++;
      ADV();
    }
    // { ??? } is a stub. (?? before ^5 is read with its "^".)
    if (marks == 3 && len == 3 && pos == POS_TERM) token = STUB;
    else if (marks == 2 && (ternary_due(s, pos) || is_space(LA))) token = TERNARY_OPERATOR;
  }
  END();
  return emit_op_as(s, token, c, P_OP);
}

// ---------------------------------------------------------------- interface

void *tree_sitter_raku_external_scanner_create(void) { return calloc(1, sizeof(Scanner)); }

void tree_sitter_raku_external_scanner_destroy(void *payload) { free(payload); }

// last_op, prev, flags, angle_block, heredocs, depth
#define HEAD 9

// (The stack is copied as it lies: no padding in it, and all of it fits.)
_Static_assert(sizeof(Ctx) == 20 && sizeof(Heredoc) == 8, "a context or a heredoc has padding");
_Static_assert(HEAD + sizeof(Heredoc) * MAX_HEREDOCS + sizeof(Ctx) * MAX_STACK <= TREE_SITTER_SERIALIZATION_BUFFER_SIZE, "the scanner's state doesn't fit");

unsigned tree_sitter_raku_external_scanner_serialize(void *payload, char *buffer) {
  Scanner *s = payload;
  if (!s) return 0;
  unsigned n = 0;
  memcpy(buffer + n, &s->last_op, 4);
  n += 4;
  buffer[n++] = (char)s->prev;
  buffer[n++] = (char)s->flags;
  buffer[n++] = (char)s->angle_block;
  buffer[n++] = (char)s->heredocs;
  buffer[n++] = (char)s->depth;
  memcpy(buffer + n, s->heredoc, sizeof(Heredoc) * s->heredocs);
  n += (unsigned)sizeof(Heredoc) * s->heredocs;
  memcpy(buffer + n, s->stack, sizeof(Ctx) * s->depth);
  n += (unsigned)sizeof(Ctx) * s->depth;
  return n;
}

void tree_sitter_raku_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
  Scanner *s = payload;
  if (!s) return;
  memset(s, 0, sizeof *s);
  if (length < HEAD) return;
  unsigned n = 0;
  memcpy(&s->last_op, buffer + n, 4);
  n += 4;
  s->prev = (uint8_t)buffer[n++];
  s->flags = (uint8_t)buffer[n++];
  s->angle_block = (uint8_t)buffer[n++];
  uint8_t heredocs = (uint8_t)buffer[n++];
  uint8_t depth = (uint8_t)buffer[n++];
  if (heredocs > MAX_HEREDOCS || depth > MAX_STACK || length != HEAD + sizeof(Heredoc) * heredocs + sizeof(Ctx) * depth) {
    memset(s, 0, sizeof *s);
    return;
  }
  s->heredocs = heredocs;
  s->depth = depth;
  memcpy(s->heredoc, buffer + n, sizeof(Heredoc) * heredocs);
  n += (unsigned)sizeof(Heredoc) * heredocs;
  memcpy(s->stack, buffer + n, sizeof(Ctx) * depth);
}

bool tree_sitter_raku_external_scanner_scan(void *payload, TSLexer *l, const bool *valid_symbols) {
  Scanner *s = payload;
  (void)valid_symbols;
  if (!s) return false;
  if (s->angle_block) s->angle_block--;
  for (int turns = 0; turns < 8; turns++) {
    Ctx *t = top(s);
    int token = !t || t->kind == C_CODE ? scan_code(s, l) : t->kind == C_STRING ? scan_string(s, l, false) : t->kind == C_REGEX ? scan_regex(s, l) : scan_pod(s, l);
    if (token == AGAIN) continue;
    if (token < 0) return false;
    // A regex's own signs are the regex's colour, so it reads as one thing.
    if (token == OPERATOR && t && t->kind == C_REGEX) token = REGEX;
    l->result_symbol = (TSSymbol)token;
    return true;
  }
  return false;
}
